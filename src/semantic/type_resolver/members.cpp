// TypeResolver: : resolveExprInner's
// `is Expr.Index`, `is Expr.Member` and `is Expr.MethodCall` branches.
#include "semantic/type_resolver.h"

#include "base/collections.h"
#include "base/failure.h"
#include "base/numbers.h"
#include "base/text.h"
#include "frontend/ast_util.h"
#include "frontend/operators.h"
#include "ir/mangling.h"
#include "semantic/spec_members.h"
#include "semantic/collection_arguments.h"
#include "semantic/member_types.h"
#include "stdlib/az_stdlib.h"

#include <algorithm>

namespace azora {

IrType TypeResolver::resolveIndex(const ExprIndex& expr) {
    // `p.*[i]` on a `T*` reads the i-th slot of the buffer: the deref and the
    // index are one operation, which is what replaced `(*p)[i]`. Only when the
    // pointee is not itself indexable - a `Array<T>*` is dereferenced and then
    // indexed, as written.
    IrType targetType = bufferPointerType(expr.target);
    if (!targetType) targetType = resolveExpr(expr.target);
    if (!targetType) return IrType{};
    // `v[i]` - a lane of a SIMD vector.
    if (irIs<IrTypeVector>(targetType)) return resolveVectorIndex(expr, targetType);
    // A pack's own `oper[]`, or the one a spec declares - `xs[i]` on a
    // `List<Int>` is the spec's subscript, typed by the receiver's arguments
    // and dispatched like any member of it.
    if (const IrTypeNamed* named = irAs<IrTypeNamed>(targetType)) {
        IrType resolved;
        auto mangled = table.lookupMethod(named->name, "oper[]");
        if (!mangled && SpecMembers::overloaded(table, named->name, "oper[]")) {
            resolved = resolveExpr(expr.index);
            if (!resolved) return IrType{};
            mangled = table.lookupOperator(named->name, "oper[]", operandKeyOf(resolved), literalOperandOf(expr.index));
        }
        if (resolved && !mangled) {
            errors.push_back("line " + str(expr.line) + ": no subscript of '" + shown(targetType) + "' takes " + shown(resolved));
            return {};
        }
        if (mangled) {
            std::optional<FunctionSymbol> op;
            if (const FunctionSymbol* function = table.lookupFunction(*mangled)) op = instantiateMember(arena, table, *named, *function);
            IrType lastParam = op && !op->params.empty() ? op->params.back().second : IrType{};
            IrType key = subscriptArgument(expr.index, lastParam, targetType, expr.line, "index", resolved);
            if (!key) return IrType{};
            checkOperatorUse("oper[]", *mangled, key, expr.line, expr.index, targetType, expr.target);
            return op ? op->returnType : IrTypes::any();
        }
        if (const SpecMethodSig* sig = table.lookupSpecMethod(named->name, "oper[]")) {
            SpecMethodSig required = instantiateSpecMember(arena, table, *named, *sig);
            IrType first = required.paramTypes.empty() ? IrType{} : required.paramTypes.front();
            if (!subscriptArgument(expr.index, first, targetType, expr.line)) return IrType{};
            return required.returnType;
        }
    }
    // Map indexing: `map[key]` - key may be any type.
    if (const IrTypeMap* map = irAs<IrTypeMap>(targetType)) {
        if (!resolveExpr(expr.index)) return IrType{};
        return map->value;
    }
    // Pointer indexing: `ptr[i]` -> the i-th element (C++-style *(ptr+i)).
    if (const IrTypePointer* pointer = irAs<IrTypePointer>(targetType)) {
        if (!resolveExpr(expr.index)) return IrType{};
        return pointer->inner;
    }
    // String indexing: `s[i]` -> the i-th character.
    if (irIs<IrTypeString>(targetType)) {
        IrType idxType = resolveExpr(expr.index);
        if (!idxType) return IrType{};
        if (!irEquals(idxType, IrTypes::intType())) {
            errors.push_back("line " + str(expr.line) + ": string index must be Int, got " + toString(idxType));
            return IrType{};
        }
        return IrTypes::charType();
    }
    // A type that declares no subscript cannot be indexed. Only a type
    // parameter nothing has bound is left to the value it turns out to be.
    if (const IrTypeNamed* named = irAs<IrTypeNamed>(targetType)) {
        if (!resolveExpr(expr.index)) return IrType{};
        if (isUnboundTypeParam(targetType)) return IrTypes::any();
        errors.push_back("line " + str(expr.line) + ": '" + shown(targetType) + "' cannot be indexed - it has no 'oper[]'; write 'impl Index<…> for " + named->name +
                         " { oper[] &.(index: …): … }'");
        return IrType{};
    }
    IrType indexType = resolveExpr(expr.index);
    if (!indexType) return IrType{};
    if (!irEquals(indexType, IrTypes::intType())) {
        errors.push_back("line " + str(expr.line) + ": array index must be Int, got " + toString(indexType));
        return IrType{};
    }
    // Primitive sets are list-backed, so `s[i]` indexes by position (like an array).
    if (const IrTypeArray* array = irAs<IrTypeArray>(targetType)) return array->element;
    if (const IrTypeSet* set = irAs<IrTypeSet>(targetType)) return set->element;
    errors.push_back("line " + str(expr.line) + ": cannot index into " + toString(targetType) + " (not an array)");
    return IrType{};
}

IrType TypeResolver::resolveMember(const Expr& whole) {
    const ExprMember& expr = cast<ExprMember>(whole);
    const ExprIdentifier* targetName = as<ExprIdentifier>(expr.target);
    // `T.member` where `T` is a type parameter: the member is one of `Type`'s,
    // declared in the standard library. What is readable and what it yields
    // come from that declaration, not from a list here. Checked before anything
    // looks at the target, which is a type rather than an expression and would
    // not resolve as one.
    if (targetName && currentFuncTypeParams.contains(targetName->name)) {
        IrType meta = typeMetaMember(expr.name);
        if (!meta) meta = typeMetaMemberFallback(expr.name);
        if (meta) return meta;
    }
    if (const ExprCall* query = parameterQuery(expr.target, "__annotMeta")) {
        if (IrType declared = decoratorFieldType(*query, expr.name)) return declared;
    }
    if (std::optional<std::string> path = movablePath(whole)) checkNotMoved(*path, expr.line);
    // A union member read reinterprets storage; see requireUnsafeForUnion.
    if (std::optional<std::string> unionName = unionNameOf(inferredTargetType(expr.target))) requireUnsafeForUnion(*unionName, expr.line);
    // Enum variant: `Color.Red` -> Named type carrying the enum identity
    // (enables exhaustiveness checking in `when`; runtime value is still a string).
    if (targetName) {
        if (const std::vector<std::string>* variants = table.lookupEnum(targetName->name)) {
            if (contains(*variants, expr.name)) return make(arena, IrTypeNamed{table.canonicalTypeName(targetName->name)});
            errors.push_back("line " + str(expr.line) + ": enum '" + targetName->name + "' has no variant '" + expr.name + "'");
            return IrType{};
        }
        // A plain error case has its set’s type even though its run-time representation is the case name.
        if (const std::vector<std::string>* errs = table.lookupFail(targetName->name)) {
            if (contains(*errs, expr.name)) return make(arena, IrTypeNamed{table.canonicalTypeName(targetName->name)});
            errors.push_back("line " + str(expr.line) + ": error-set '" + targetName->name + "' has no variant '" + expr.name + "'");
            return IrType{};
        }
        // Slot no-payload construction: SlotName.Variant (no parens)
        if (const SlotVariants* slotVariants = table.lookupSlot(targetName->name)) {
            auto variant = std::find_if(slotVariants->begin(), slotVariants->end(), [&](const auto& v) { return v.first == expr.name; });
            if (variant != slotVariants->end() && variant->second.empty()) {
                return make(arena, IrTypeNamed{table.canonicalTypeName(targetName->name)});
            }
        }
    }
    return resolveMemberOf(whole, resolveExpr(expr.target));
}

IrType TypeResolver::resolveMemberOf(const Expr& whole, const IrType& resolvedTarget) {
    if (!resolvedTarget) return IrType{};
    const ExprMember& expr = cast<ExprMember>(whole);
    // Auto-deref: member access on a pointer reads through it (`p.v` == `(*p).v`).
    const IrTypePointer* pointer = irAs<IrTypePointer>(resolvedTarget);
    IrType targetType = pointer ? pointer->inner : resolvedTarget;
    const IrTypeNamed* named = irAs<IrTypeNamed>(targetType);
    // `v.x` - a SIMD vector's lanes 0 to 3 by name.
    if (irIs<IrTypeVector>(targetType)) {
        if (std::optional<int32_t> lane = vectorLaneNamed(expr.name)) return resolveVectorLane(targetType, *lane, expr.name, expr.line);
    }
    if (expr.name == "name" && named && hasEnumName(table, *named)) {
        if (!AzStdlib::checkBridgeProperty("std.core.Enum", expr.name, expr.line, "String", &errors)) return IrType{};
        return IrTypes::string();
    }
    // `key.value` - the fixed value a valued enum's case carries.
    if (expr.name == "value" && named) {
        if (const EnumValues* values = table.lookupEnumValues(named->name)) {
            if (!AzStdlib::checkBridgeProperty("std.core.ValuedEnum", expr.name, expr.line, "V", &errors)) return IrType{};
            return values->type;
        }
    }
    // `pair.0` - a tuple's components are positional.
    std::optional<int32_t> position = toIntOrNull(expr.name, 10);
    if (const IrTypeTuple* tuple = irAs<IrTypeTuple>(targetType); tuple && position) {
        return tuplePart(whole, *tuple, *position);
    }
    // How many an aggregate holds is native to it - the backends all know, and
    // no library declares it. An array belongs in this list as much as a map, a
    // set or a string does.
    if ((expr.name == "length" || expr.name == "size") &&
        (irIs<IrTypeMap>(targetType) || irIs<IrTypeSet>(targetType) || irIs<IrTypeArray>(targetType) || irIs<IrTypeString>(targetType))) {
        return IrTypes::intType();
    }
    // A member `impl … for Tuple<...T>` provides, for a shape not yet
    // specialized: it will be, and this read is resolved again then.
    if (const IrTypeTuple* tuple = irAs<IrTypeTuple>(targetType)) {
        if (!declaredAggregateMember(targetType, expr.name) && demandTupleMember(*tuple, expr.name)) return IrTypes::any();
    }
    if (declaredAggregateMember(targetType, expr.name)) {
        if (aggregateFieldIsUnsafe(targetType, expr.name) && !unsafeContext) {
            errors.push_back("line " + str(expr.line) + ": '" + expr.name + "' is an unsafe member of '" + toString(targetType) +
                             "' and is only readable inside an 'unsafe' block or an 'unsafe func'");
            return IrType{};
        }
        return declaredAggregateMember(targetType, expr.name);
    }
    if (named) return resolveNamedMember(expr, *named, targetType);
    // An erased generic is `Any`, and which concrete type it will be is not
    // known here - `element.hash` inside a container over `T` is the case that
    // matters. A method call on `Any` already defers to runtime and so does a
    // comparison (`resolveBinaryType`); a property has to, for the same reason
    // and on the same grounds.
    if (irEquals(targetType, IrTypes::any())) return IrTypes::any();
    // `Hash`'s member on a built-in. A primitive's `Hash` conformance states
    // the conformance in std; the value comes from the backend rather than from
    // a written member, so there is nothing in the method table to find.
    if (expr.name == "hash") {
        if (std::optional<std::string> reason = hashRefusal(targetType)) {
            // The reason a floating-point field cannot derive `Hash`, too.
            std::string why = IrTypes::isNumeric(targetType) && !IrTypes::isInteger(targetType)
                                  ? ": equal values must hash equally, and NaN is not equal to itself"
                                  : "";
            errors.push_back("line " + str(expr.line) + ": cannot hash a '" + shown(targetType) + "' value - " + *reason + why);
            return IrType{};
        }
        return IrTypes::ulongType();
    }
    // A primitive receiver keys the method table by its source type name
    // (`impl Int { prop seconds[self&] }`), the same way a method call on one
    // does. Without this a property extension on Int would parse and lower but
    // never resolve.
    std::optional<std::string> mangled = table.lookupMethod(toString(targetType), expr.name);
    if (mangled) table.stability.member(*mangled, toString(targetType), expr.name, expr.line, expr.column);
    const FunctionSymbol* prop = mangled ? table.lookupFunction(*mangled) : nullptr;
    if (prop && prop->params.size() == 1 && prop->memberCallStyle != MemberCallStyle::METHOD) return prop->returnType;
    if (prop) {
        errors.push_back("line " + str(expr.line) + ": member '" + expr.name + "' on " + toString(targetType) + " requires a method call");
        return IrType{};
    }
    errors.push_back("line " + str(expr.line) + ": no member '" + expr.name + "' on " + toString(targetType));
    return IrType{};
}

/** Member access on a value of a named type. */
IrType TypeResolver::resolveNamedMember(const ExprMember& expr, const IrTypeNamed& named, const IrType& targetType) {
    // Spec-typed value: a property/requirement declared by the spec (e.g.
    // `map.size` where `map: Map<K,V>` - a spec) resolves to the spec's declared
    // prop type and dispatches to the impl.
    if (const IrType* specProp = table.lookupSpecProp(named.name, expr.name)) {
        table.stability.specMember(named.name, expr.name, expr.line, expr.column);
        if (const SpecMethodSig* sig = table.lookupSpecMethod(named.name, expr.name)) {
            checkSpecOwnerBound(expr.name, named, sig->whereClause, expr.target, expr.line);
            if (lentOrNone(sig->returnTypeRef)) lentResults[static_cast<const void*>(&expr)] = sig->returnTypeRef;
            return instantiateSpecMember(arena, table, named, *sig).returnType;
        }
        return *specProp;
    }
    const StructType* structType = table.lookupStruct(named.name);
    // A conditional field belongs to some layouts and not others, so membership
    // is asked of the specialization. An application that is not yet concrete
    // falls back to the template.
    if (!specializedLayoutHasField(named, expr.name)) {
        errors.push_back("line " + str(expr.line) + ": no member '" + expr.name + "' on " + toString(targetType));
        return IrType{};
    }
    const StructField* field = structType ? structType->field(expr.name) : nullptr;
    // `unsafe fin data: T*` - the obligation the field carries travels with
    // it, so reading it needs the scope that accepts one.
    if (field && field->isUnsafe && !unsafeContext) {
        errors.push_back("line " + str(expr.line) + ": '" + expr.name + "' is an unsafe member of '" + named.name +
                         "' and is only readable inside an 'unsafe' block or an 'unsafe func'");
        return IrType{};
    }
    if (field) {
        table.stability.field(named.name, expr.name, expr.line, expr.column);
        if (!canAccessMember(named.name, expr.name, field->visibility)) {
            reportInaccessible(expr.line, "field", named.name, expr.name, field->visibility);
            return IrType{};
        }
        return substituteFieldType(*structType, expr.name, named, field->type);
    }
    // Check for a computed property/callback member.
    if (std::optional<std::string> mangled = table.lookupMethod(named.name, expr.name)) {
        table.stability.member(*mangled, named.name, expr.name, expr.line, expr.column);
        const FunctionSymbol* func = table.lookupFunction(*mangled);
        if (func && func->params.size() == 1 && func->memberCallStyle != MemberCallStyle::METHOD) {
            if (!canAccessMember(named.name, expr.name, func->visibility)) {
                reportInaccessible(expr.line, "property", named.name, expr.name, func->visibility);
                return IrType{};
            }
            // A property is available where its bounds on the type's
            // parameters hold, as a method is.
            checkOwnerBound(expr.name, named, *func, expr.target, expr.line);
            if (lentOrNone(func->returnTypeRef)) lentResults[static_cast<const void*>(&expr)] = func->returnTypeRef;
            rememberMemberCall(const_cast<ExprMember&>(expr).typedCopy, expr.target, named, *func, {});
            return instantiateMember(arena, table, named, *func).returnType;
        }
        errors.push_back("line " + str(expr.line) + ": member '" + expr.name + "' on " + named.name + " requires a method call");
        return IrType{};
    }
    if (contains(expr.name, '@') && !Operators::isMember(expr.name)) {
        errors.push_back("line " + str(expr.line) + ": no implementation of '" + substringBefore(expr.name, "@") + "<" +
                         substringAfter(expr.name, "@") + ">' on " + sourcePackTypeName(named.name));
        return IrType{};
    }
    if (!Operators::isMember(expr.name) && SpecMembers::overloaded(table, named.name, expr.name)) {
        errors.push_back("line " + str(expr.line) + ": ambiguous property '" + expr.name + "' on " + sourcePackTypeName(named.name) +
                         ", select a target type with '." + expr.name + "<T>'");
        return IrType{};
    }
    const IrTypeNamed* dereferenced = userDerefType(named);
    const StructField* derefField = nullptr;
    std::optional<std::string> derefMethod;
    if (dereferenced) {
        const StructType* derefStruct = table.lookupStruct(dereferenced->name);
        derefField = derefStruct ? derefStruct->field(expr.name) : nullptr;
        derefMethod = table.lookupMethod(dereferenced->name, expr.name);
    }
    if (derefField) {
        table.stability.field(dereferenced->name, expr.name, expr.line, expr.column);
        return derefField->type;
    }
    if (derefMethod) {
        table.stability.member(*derefMethod, dereferenced->name, expr.name, expr.line, expr.column);
        const FunctionSymbol* func = table.lookupFunction(*derefMethod);
        if (func && func->params.size() == 1 && func->memberCallStyle != MemberCallStyle::METHOD) return func->returnType;
        errors.push_back("line " + str(expr.line) + ": member '" + expr.name + "' on " + dereferenced->name + " requires a method call");
        return IrType{};
    }
    errors.push_back("line " + str(expr.line) + ": no member '" + expr.name + "' on pack " + sourcePackTypeName(named.name));
    return IrType{};
}

IrType TypeResolver::resolveMethodCall(const ExprMethodCall& expr) {
    // `y.require()` / `y.take()` ask the optional itself, narrowed or not.
    if (isOptionalUnwrap(expr.name) && expr.args.empty()) {
        if (const ExprIdentifier* id = as<ExprIdentifier>(expr.target)) unwrapReceivers.push_back(id);
    }
    // `#expr` (oper#) - hash; returns ULong regardless of operand type (the
    // operand may be a generic K erased to Any, whose concrete type supplies
    // oper# at runtime).
    if (expr.name == "oper#") {
        resolveExpr(expr.target);
        return IrTypes::ulongType();
    }
    // An array whose elements a loop took is whole again once there are none.
    if (expr.name == "clear" && expr.args.empty() && !emptiedArrays.empty()) {
        if (std::optional<std::string> path = movablePath(expr.target); path && emptiedArrays.contains(*path)) placeRestored(*path);
    }
    // `x.clone()` - the `Clone` member. Compiler-provided for any conforming
    // type that does not write one, so it resolves here rather than needing a
    // body per type. A clone of a T is a T.
    if (expr.name == "clone" && expr.args.empty()) {
        if (IrType cloned = resolveDefaultClone(expr)) return cloned;
    }
    // `opt.require()` / `opt.take()` - the optional's value, without the
    // optional. Both are the read half of moving out of an optional (§17); the
    // IR generator adds the guard and the write that empties it. Typed here
    // rather than looked up so that every optional has them, whatever it wraps.
    if (isOptionalUnwrap(expr.name) && expr.args.empty()) {
        IrType targetType = inferredTargetType(expr.target);
        if (const IrTypeNullable* nullable = irAs<IrTypeNullable>(targetType)) {
            resolveExpr(expr.target);
            return nullable->inner;
        }
        // `take` is an ordinary method name a type may declare, so anything
        // that is not an optional goes to the usual lookup. Nothing else
        // declares `require`, so say what went wrong.
        if (expr.name == "require" && targetType) {
            const ExprIdentifier* id = as<ExprIdentifier>(expr.target);
            errors.push_back("line " + str(expr.line) + ": 'require()' needs an optional, but " + (id ? id->name : std::string("the value")) +
                             " is " + toString(targetType));
            return targetType;
        }
    }
    // Slot construction: SlotName.Variant(args) - check BEFORE resolving target
    if (const ExprIdentifier* id = as<ExprIdentifier>(expr.target)) {
        if (const SlotVariants* slotVariants = table.lookupSlot(id->name)) {
            auto variant = std::find_if(slotVariants->begin(), slotVariants->end(), [&](const auto& v) { return v.first == expr.name; });
            if (variant != slotVariants->end()) {
                return resolveCase(expr, id->name, variant->second);
            }
        }
    }
    // User-defined method on a struct: obj.method(args) -> Type_method(self, args)
    IrType targetType = resolveExpr(expr.target);
    if (!targetType) return IrType{};
    if (const IrTypeNamed* named = irAs<IrTypeNamed>(targetType)) {
        if (std::optional<IrType> resolved = resolveNamedMethodCall(expr, *named)) return *resolved;
    }
    // Primitive impl targets use their source type name as the method-table
    // key (`impl Int { … }`). They are native IR types rather than Named packs,
    // but otherwise follow the same call contract: an implicit receiver
    // followed by args.
    const IrTypeTuple* tuple = irAs<IrTypeTuple>(targetType);
    if (tuple) {
        std::optional<std::string> mangled = table.lookupMethod(tupleMemberOwner(*tuple), expr.name);
        if (!mangled && demandTupleMember(*tuple, expr.name)) {
            for (const Expr& arg : expr.args) resolveExpr(arg);
            return IrTypes::any();
        }
    }
    if (!irIs<IrTypeNamed>(targetType)) {
        std::optional<std::string> mangled = tuple ? table.lookupMethod(tupleMemberOwner(*tuple), expr.name) : std::nullopt;
        if (!mangled) mangled = table.lookupMethod(toString(targetType), expr.name);
        if (mangled) {
            table.stability.member(*mangled, toString(targetType), expr.name, expr.line, expr.column);
            const FunctionSymbol* func = table.lookupFunction(*mangled);
            if (!func) failWith(FailureKind::NullPointer, "");
            // One with type parameters of its own binds them as a pack's does.
            if (!tuple && !func->typeParams.empty()) {
                if (std::optional<IrType> resolved = resolveNamedMethodCall(expr, IrTypeNamed{toString(targetType)})) return *resolved;
            }
            if (!requireReactiveCaller(*func, expr.line)) return IrType{};
            if (!requireTestCaller(func->name, expr.line, toString(targetType) + "." + expr.name)) return IrType{};
            int64_t declared = (int64_t)func->params.size() - 1;
            if ((int64_t)expr.args.size() != declared) {
                errors.push_back("line " + str(expr.line) + ": method '" + expr.name + "' expects " + str((long long)declared) + " args, got " +
                                 str((long long)expr.args.size()));
                return IrType{};
            }
            for (size_t i = 0; i < expr.args.size(); i++) {
                const IrType& paramType = func->params[i + 1].second;
                IrType argType = resolveContextualArgument(expr.args[i], paramType);
                if (!argType) return IrType{};
                if (!isCompatible(paramType, adoptLiteralType(expr.args[i], argType, paramType))) {
                    errors.push_back("line " + str(expr.line) + ": arg " + str((long long)i + 1) + " of '" + expr.name + "': expected " +
                                     shown(paramType) + ", got " + shown(argType));
                }
            }
            return func->returnType;
        }
    }
    // Universal infix (`a @to b` -> `to(a, b)`): a free function that applies
    // to any receiver. Checked after real methods so those win.
    std::optional<std::string> infix = table.lookupUniversalInfix(expr.name);
    if (const FunctionSymbol* infixFn = infix ? table.lookupFunction(*infix) : nullptr) {
        if (!requireReactiveCaller(*infixFn, expr.line)) return IrType{};
        if (!requireTestCaller(infixFn->name, expr.line)) return IrType{};
        int64_t declared = (int64_t)infixFn->params.size() - 1;  // exclude the receiver `self`
        if ((int64_t)expr.args.size() != declared) {
            errors.push_back("line " + str(expr.line) + ": infix '" + expr.name + "' expects " + str((long long)declared) + " operand(s), got " +
                             str((long long)expr.args.size()));
            return IrType{};
        }
        for (size_t i = 0; i < expr.args.size(); i++) {
            IrType argType = resolveExpr(expr.args[i]);
            if (!argType) return IrType{};
            const IrType& paramType = infixFn->params[i + 1].second;
            if (!isCompatible(paramType, argType)) {
                errors.push_back("line " + str(expr.line) + ": operand " + str((long long)i + 1) + " of '" + expr.name + "': expected " +
                                 shown(paramType) + ", got " + shown(argType));
            }
        }
        return infixFn->returnType;
    }
    // Builtin string methods
    if (irIs<IrTypeString>(targetType)) return resolveStringMethod(expr.name, expr.args, expr.line);
    // Builtin array methods
    if (const IrTypeArray* array = irAs<IrTypeArray>(targetType)) {
        if ((expr.name == "add" || expr.name == "insert" || expr.name == "remove" || expr.name == "fill") &&
            !checkValueMutable(expr.target, expr.line, "resize an array")) {
            return IrType{};
        }
        if (expr.name == "add") checkNotWalked(expr.target, "add to", expr.line);
        if (expr.name == "insert") checkNotWalked(expr.target, "insert into", expr.line);
        if (startsWith(expr.name, "remove") || expr.name == "pop") checkNotWalked(expr.target, "remove from", expr.line);
        if (expr.name == "clear") checkNotWalked(expr.target, "clear", expr.line);
        IrType result = resolveArrayMethod(expr.name, expr.args, *array, expr.line);
        if (expr.name == "add" && expr.args.size() == 1) keepClosure(expr.target, expr.args[0]);
        if (expr.name == "insert" && expr.args.size() == 2) keepClosure(expr.target, expr.args[1]);
        collectionChanged(expr, array->element);
        return result;
    }
    if (const IrTypeSet* set = irAs<IrTypeSet>(targetType)) {
        IrType result = resolveSetMethod(expr.name, expr.args, *set, expr.line);
        if (expr.name == "add" && expr.args.size() == 1) keepClosure(expr.target, expr.args[0]);
        collectionChanged(expr, set->element);
        return result;
    }
    if (const IrTypeMap* map = irAs<IrTypeMap>(targetType)) {
        IrType result = resolveMapMethod(expr.name, expr.args, *map, expr.line);
        if (expr.name == "put" && expr.args.size() == 2) keepClosure(expr.target, expr.args[1]);
        collectionChanged(expr, map->value);
        return result;
    }
    if (IrType bound = boundMemberType(expr)) return bound;
    return resolveBuiltinMethod(expr.target, targetType, expr.name, expr.args, expr.line);
}

/**
 * Method calls on a value of a named type. A value is a `return` from the branch (none inside it: a failure);
 * none falls through to the primitive, infix and builtin lookups.
 */
std::optional<IrType> TypeResolver::resolveNamedMethodCall(const ExprMethodCall& expr, const IrTypeNamed& named) {
    IrType selectedArgument;
    if (expr.args.size() == 1 && !Operators::isMember(expr.name) && !table.lookupMethod(named.name, expr.name) &&
        SpecMembers::overloaded(table, named.name, expr.name)) {
        selectedArgument = resolveExpr(expr.args.front());
        if (!selectedArgument) return IrType{};
        std::string selected = expr.name + "@" + toString(selectedArgument);
        if (!table.lookupMethod(named.name, selected)) {
            errors.push_back("line " + str(expr.line) + ": no implementation of '" + expr.name + "' takes " + shown(selectedArgument));
            return IrType{};
        }
        const_cast<ExprMethodCall&>(expr).name = selected;
    }
    if (std::optional<std::string> mangled = table.lookupMethod(named.name, expr.name)) {
        const FunctionSymbol* declaredFunc = table.lookupFunction(*mangled);
        if (!declaredFunc) failWith(FailureKind::NullPointer, "");
        FunctionSymbol func = instantiateMember(arena, table, named, *declaredFunc);
        // The erased slot of a container of borrows accepts a view of its element.
        if (const auto* receiver = as<TypeRefNamed>(unborrowed(declaredRefOf(expr.target)))) {
            const auto* pack = table.lookupStruct(named.name);
            if (pack && receiver->name == named.name && receiver->args.size() == pack->typeParams.size()) {
                for (size_t j = 0; j < func.paramTypeRefs.size(); ++j) {
                    const auto* param = as<TypeRefNamed>(func.paramTypeRefs[j]);
                    if (!param || !param->args.empty()) continue;
                    for (size_t k = 0; k < receiver->args.size(); ++k) {
                        if (param->name == pack->typeParams[k] && lentOrNone(receiver->args[k])) func.sharedParams.add((int32_t)j);
                    }
                }
            }
        }
        table.semanticFacts.callable(Expr(const_cast<ExprMethodCall*>(&expr)), func, IrType(const_cast<IrTypeNamed*>(&named)));
        // `holder.peek()` lends what `peek` declares it returns, and so does a `find(id)` that may find nothing.
        if (lentOrNone(func.returnTypeRef)) lentResults[static_cast<const void*>(&expr)] = func.returnTypeRef;
        table.stability.member(*mangled, named.name, expr.name, expr.line, expr.column);
        if (!requireReactiveCaller(func, expr.line)) return IrType{};
        if (!requireTestCaller(func.name, expr.line, named.name + "." + expr.name)) return IrType{};
        if (func.memberCallStyle == MemberCallStyle::PROPERTY) {
            errors.push_back("line " + str(expr.line) + ": property '" + expr.name + "' must be accessed without parentheses");
            return IrType{};
        }
        // Expanded before anything is typed, where what it is called on states its type.
        if (func.isInline && !func.typeParams.empty() && func.memberCallStyle == MemberCallStyle::NORMAL) {
            errors.push_back("line " + str(expr.line) + ": '" + expr.name + "' is an inline member with a type parameter, so the '" +
                             sourcePackTypeName(named.name) + "' it is called on must be a name declared with that type");
            return IrType{};
        }
        if (!canAccessMember(named.name, expr.name, func.visibility)) {
            reportInaccessible(expr.line, "method", named.name, expr.name, func.visibility);
            return IrType{};
        }
        // A member that changes its receiver needs a receiver that may be
        // changed, as a `p!` argument does.
        if (func.exclusiveParams.contains(0) && !checkValueMutable(expr.target, expr.line, "call '" + expr.name + "', which changes its receiver,")) {
            return IrType{};
        }
        // `self`, and anything the member reads from the block the call sits
        // in, are not written at the call.
        int32_t declared = (int32_t)func.params.size() - 1 - func.contextualParams;
        // Methods take named arguments and defaults on the same terms as free
        // functions: `self` is parameter 0, so a method's own parameters are
        // offset by one throughout.
        std::optional<std::vector<Expr>> positioned = positionMethodArguments(expr, func, declared);
        if (!positioned) return IrType{};
        if ((int64_t)positioned->size() > declared) {
            errors.push_back("line " + str(expr.line) + ": method '" + expr.name + "' expects " + str(declared) + " args, got " +
                             str((long long)positioned->size()));
            return IrType{};
        }
        // A method's own type parameters are inferred from the call, exactly
        // as a generic free function's are, so a declared type naming one
        // cannot be compared literally.
        bool methodIsGeneric = !func.typeParams.empty();
        // A written argument sits past `self` and past whatever the member
        // reads from the block the call sits in.
        int32_t writtenFrom = 1 + func.contextualParams;
        OrderedSet<std::string> typeParamSet;
        for (const std::string& p : func.typeParams) typeParamSet.add(p);
        // What the receiver binds - `Box<Int>`'s `T` - as `instantiateMember`
        // reads it. An erased or unbound one stays unbound and is not compared.
        Bindings ownBindings;
        const std::vector<std::string>* ownerParams = nullptr;
        if (const StructType* s = table.lookupStruct(named.name)) ownerParams = &s->typeParams;
        else if (const SpecSymbol* spec = table.lookupSpec(named.name)) ownerParams = &spec->typeParams;
        for (size_t index = 0; methodIsGeneric && ownerParams && index < ownerParams->size() && index < named.args.size(); index++) {
            const std::string& name = (*ownerParams)[index];
            if (contains(func.typeParams, name) || (index < named.constArgs.size() && named.constArgs[index])) continue;
            const IrType& arg = named.args[index];
            if (!arg || irIs<IrTypeAny>(arg) || isUnboundTypeParam(arg)) continue;
            ownBindings.set(name, {typeRefOf(arena, arg)});
        }
        for (size_t index = 0; index < func.typeParams.size() && index < expr.typeArgs.size(); index++) {
            if (!isHole(expr.typeArgs[index])) ownBindings.set(func.typeParams[index], {expr.typeArgs[index]});
        }
        Bindings boundSoFar = ownBindings;
        Bindings memberBindings;
        std::vector<PassedArgument> memberArguments;
        std::vector<CallBorrow> borrows;
        std::vector<ActiveBorrow> borrowedBefore = pendingBorrows;
        if (std::optional<CallBorrow> borrow = callBorrow(expr.target, 0, func, true)) borrows.push_back(*borrow);
        std::vector<TypeRef> writtenRefs(positioned->size());
        std::vector<IrType> argTypes(positioned->size());
        for (size_t i = 0; i < positioned->size(); i++) {
            const Expr& argument = (*positioned)[i];
            if (!argument) continue;
            int32_t parameter = (int32_t)i + writtenFrom;
            IrType paramType = azora::at(func.params, parameter).second;
            if (methodIsGeneric && (size_t)parameter < func.paramTypeRefs.size()) writtenRefs[i] = func.paramTypeRefs[(size_t)parameter];
            // The arguments before this one already say what `U` is.
            if (writtenRefs[i] && CollectionArguments::needsContext(*this, argument)) {
                auto pattern = [&](size_t j) {
                    size_t at = j + writtenFrom;
                    return at < func.paramTypeRefs.size() ? func.paramTypeRefs[at] : TypeRef{};
                };
                if (auto known = CollectionArguments::expected(*this, i, *positioned, argTypes, typeParamSet, pattern, ownBindings, &named)) {
                    paramType = known;
                }
            } else if (writtenRefs[i] && takesItsTypeFromContext(argument) && mentionsOwnTypeParameter(writtenRefs[i], typeParamSet)) {
                if (TypeRef known = boundMemberParameter(writtenRefs[i], named, typeParamSet, boundSoFar)) paramType = IrTypes::resolve(arena, known);
            }
            IrType argType = selectedArgument && i == 0 ? selectedArgument : resolveContextualArgument(argument, paramType);
            if (!argType) return IrType{};
            recordInlineTarget(argument, paramType, named.name, expr.name, *mangled);
            argTypes[i] = argType;
            if (writtenRefs[i]) unifyTypeArguments(writtenRefs[i], argType, typeParamSet, boundSoFar);
            if (methodIsGeneric && func.whereClause && (size_t)parameter < func.paramTypeRefs.size()) {
                const TypeRef& ref = func.paramTypeRefs[(size_t)parameter];
                unifyTypeArguments(ref, argType, typeParamSet, memberBindings);
                memberArguments.push_back(PassedArgument{ref, argument, argType});
            }
            // One written in terms of the member's own type parameters is
            // checked once the call has bound them, below.
            bool bindsOwn = writtenRefs[i] && mentionsOwnTypeParameter(writtenRefs[i], typeParamSet);
            if (!bindsOwn && !isCompatible(paramType, adoptLiteralType(argument, argType, paramType))) {
                errors.push_back("line " + str(expr.line) + ": arg " + str((long long)i + 1) + " of '" + expr.name + "': expected " + shown(paramType) +
                                 ", got " + shown(argType));
            }
            // A method's borrowed parameters ask what a function's do.
            if (borrowsParameter(func, parameter)) {
                checkNotGivenToBorrow(argument, parameter, func, expr.name, expr.line);
            }
            if (func.exclusiveParams.contains(parameter)) {
                std::string name = (size_t)parameter < func.paramNames.size() ? func.paramNames[(size_t)parameter] : str((long long)i + 1);
                checkValueMutable(argument, expr.line, "borrow mutably for parameter '" + name + "'");
            } else if (!func.sharedParams.contains(parameter)) {
                // By value, a method's parameter owns what it gets, as a function's does.
                checkLend(argument, parameter, func, expr.name, expr.line);
                if (!isLend(argument)) checkArgumentTransfer(argument, argType, func, parameter, expr.line);
            }
            if (std::optional<CallBorrow> borrow = callBorrow(argument, parameter, func)) borrows.push_back(*borrow);
        }
        checkCallBorrowsApart(borrows, expr.name, expr.line, borrowedBefore);
        callChanges(borrows, expr.name, expr.line);
        if (methodIsGeneric) {
            ownBindings = checkGenericMemberArguments(expr.name, typeParamSet, expr.typeArgs, std::move(ownBindings), writtenRefs, *positioned,
                                                      argTypes, expr.line);
        }
        rememberMemberCall(const_cast<ExprMethodCall&>(expr).typedCopy, expr.target, named, *declaredFunc, ownBindings, *positioned, argTypes);
        std::vector<std::pair<int32_t, Expr>> passed{{0, expr.target}};
        for (size_t i = 0; i < positioned->size(); i++) passed.emplace_back((int32_t)i + writtenFrom, (*positioned)[i]);
        rememberLenders(&expr, func, passed);
        storedByCall(func, passed, expr.line);
        for (size_t i = 0; i < positioned->size(); i++) {
            int32_t parameter = (int32_t)i + writtenFrom;
            if (!(*positioned)[i] && !func.defaults.contains(parameter)) {
                errors.push_back("line " + str(expr.line) + ": method '" + expr.name + "' has no argument for '" +
                                 azora::at(func.params, parameter).first + "' and it has no default");
                return IrType{};
            }
        }
        // A method's own bounds, decided for the types its arguments bind - as
        // a generic function's are.
        if (!memberBindings.empty()) checkMemberConstraints(expr.name, func.typeParams, func.whereClause, memberBindings, expr.line);
        checkPassedOn(expr.name, func.typeParams, func.whereClause, memberArguments, concretelyBound(func.typeParams, memberBindings), expr.line,
                      false);
        // ...and its bounds on the type's own parameters, for the receiver.
        checkOwnerBound(expr.name, named, func, expr.target, expr.line);
        // Every receiver the member reads must actually be in scope.
        for (int32_t i = 0; i < func.contextualParams; i++) {
            const IrType& needed = azora::at(func.params, i + 1).second;
            bool inScope = std::any_of(contextualValues.begin(), contextualValues.end(), [&](const ContextFrame& frame) {
                return std::any_of(frame.values.begin(), frame.values.end(), [&](const auto& value) { return irEquals(value.second, needed); });
            });
            if (!inScope) {
                errors.push_back("line " + str(expr.line) + ": '" + expr.name + "' reads a '" + toString(needed) +
                                 "' from the block it is called in, and there is none - open one with 'with'");
                return IrType{};
            }
        }
        return memberResult(expr, func.returnTypeRef, func.returnType, named, typeParamSet, ownBindings);
    }
    if (const IrTypeNamed* dereferenced = userDerefType(named)) {
        if (std::optional<std::string> derefMethod = table.lookupMethod(dereferenced->name, expr.name)) {
            table.stability.member(*derefMethod, dereferenced->name, expr.name, expr.line, expr.column);
            const FunctionSymbol* func = table.lookupFunction(*derefMethod);
            if (!func) failWith(FailureKind::NullPointer, "");
            if (func->memberCallStyle == MemberCallStyle::PROPERTY) {
                errors.push_back("line " + str(expr.line) + ": property '" + expr.name + "' must be accessed without parentheses");
                return IrType{};
            }
            for (size_t i = 0; i < expr.args.size(); i++) {
                IrType expected = i + 1 < func->params.size() ? func->params[i + 1].second : IrType{};
                if (!resolveContextualArgument(expr.args[i], expected)) return IrType{};
            }
            return func->returnType;
        }
    }
    const StructType* structType = table.lookupStruct(named.name);
    const StructField* field = structType ? structType->field(expr.name) : nullptr;
    const IrType fieldType = field ? substituteFieldType(*structType, expr.name, named, field->type) : IrType{};
    if (const IrTypeFunction* callableField = irAs<IrTypeFunction>(fieldType)) {
        return resolveCallableArguments(sourcePackTypeName(named.name) + "." + expr.name, *callableField, expr.args, expr.line);
    }
    // Spec-typed value: dispatch to a method declared by the spec (e.g.
    // `list.get(0)` where `list: List<T>`). The concrete impl is selected at
    // runtime; here we type-check against the spec.
    if (const SpecMethodSig* sig = table.lookupSpecMethod(named.name, expr.name)) {
        SpecMethodSig specMethod = instantiateSpecMember(arena, table, named, *sig);
        table.stability.specMember(named.name, expr.name, expr.line, expr.column);
        if (specMethod.isProperty) {
            errors.push_back("line " + str(expr.line) + ": property '" + expr.name + "' must be accessed without parentheses");
            return IrType{};
        }
        if (expr.args.size() != specMethod.paramTypes.size()) {
            errors.push_back("line " + str(expr.line) + ": method '" + expr.name + "' expects " + str((long long)specMethod.paramTypes.size()) +
                             " args, got " + str((long long)expr.args.size()));
            return IrType{};
        }
        if (specMethod.receiver == ParamModifier::EXCLUSIVE &&
            !checkValueMutable(expr.target, expr.line, "call '" + expr.name + "', which changes its receiver,")) {
            return IrType{};
        }
        Bindings specBindings;
        std::vector<PassedArgument> specArguments;
        // A member's own type parameters are bound by the call, as a concrete
        // member's are: its declared type is not compared literally.
        bool specMemberIsGeneric = !specMethod.typeParams.empty();
        OrderedSet<std::string> typeParamSet;
        for (const std::string& p : specMethod.typeParams) typeParamSet.add(p);
        std::vector<TypeRef> writtenRefs(expr.args.size());
        std::vector<IrType> argTypes(expr.args.size());
        for (size_t i = 0; i < expr.args.size(); i++) {
            const IrType& paramType = specMethod.paramTypes[i];
            IrType argType = resolveContextualArgument(expr.args[i], paramType);
            if (!argType) return IrType{};
            argTypes[i] = argType;
            if (specMemberIsGeneric && i < specMethod.paramTypeRefs.size()) writtenRefs[i] = specMethod.paramTypeRefs[i];
            // One written in terms of the member's own type parameters is
            // checked once the call has bound them, below.
            bool bindsOwn = writtenRefs[i] && mentionsOwnTypeParameter(writtenRefs[i], typeParamSet);
            if (!bindsOwn && !isCompatible(paramType, adoptLiteralType(expr.args[i], argType, paramType))) {
                errors.push_back("line " + str(expr.line) + ": arg " + str((long long)i + 1) + " of '" + expr.name + "': expected " + shown(paramType) +
                                 ", got " + shown(argType));
            }
            if (specMethod.whereClause && i < specMethod.paramTypeRefs.size()) {
                const TypeRef& ref = specMethod.paramTypeRefs[i];
                unifyTypeArguments(ref, argType, typeParamSet, specBindings);
                specArguments.push_back(PassedArgument{ref, expr.args[i], argType});
            }
        }
        Bindings ownBindings;
        if (specMemberIsGeneric) {
            ownBindings = checkGenericMemberArguments(expr.name, typeParamSet, expr.typeArgs, {}, writtenRefs, expr.args, argTypes, expr.line);
        }
        checkPassedOn(expr.name, specMethod.typeParams, specMethod.whereClause, specArguments, concretelyBound(specMethod.typeParams, specBindings),
                      expr.line, false);
        // The spec's own bound on the member answers for a call through a
        // spec-typed value: no one implementation is named.
        if (!specBindings.empty()) checkMemberConstraints(expr.name, specMethod.typeParams, specMethod.whereClause, specBindings, expr.line);
        // ...and its bounds on the spec's own parameters, for the receiver.
        checkSpecOwnerBound(expr.name, named, specMethod.whereClause, expr.target, expr.line);
        return memberResult(expr, specMethod.returnTypeRef, specMethod.returnType, named, typeParamSet, ownBindings);
    }
    return std::nullopt;
}

/** The types [receiver] gives the type parameters of the pack or the spec it is, but for those a member calls its own ([own]). */
OrderedMap<std::string, TypeRef> TypeResolver::receiverTypes(const IrTypeNamed& receiver, const OrderedSet<std::string>& own) {
    const std::vector<std::string>* params = nullptr;
    if (const StructType* s = table.lookupStruct(receiver.name)) params = &s->typeParams;
    else if (const SpecSymbol* spec = table.lookupSpec(receiver.name)) params = &spec->typeParams;
    OrderedMap<std::string, TypeRef> types;
    for (size_t i = 0; params && i < params->size(); i++) {
        const std::string& name = (*params)[i];
        if (own.contains(name)) continue;
        if (i < receiver.constArgs.size() && receiver.constArgs[i]) {
            types.set(name, make(arena, TypeRefConst{*receiver.constArgs[i], std::nullopt}));
        } else {
            types.set(name, typeRefOf(arena, i < receiver.args.size() && receiver.args[i] ? receiver.args[i] : IrTypes::any()));
        }
    }
    return types;
}

/** The type of a parameter written [ref] in a member of [receiver], once [found] says enough of the member's own [params]; none before. */
TypeRef TypeResolver::boundMemberParameter(const TypeRef& ref, const IrTypeNamed& receiver, const OrderedSet<std::string>& params,
                                           const Bindings& found) {
    return boundParameterType(substituteMemberType(arena, ref, receiverTypes(receiver, params)), params, found);
}

/**
 * What the call [expr] of a member of [receiver] answers: [declared], or what [found] makes of it where it is written ([ref]) in
 * the member's own type parameters [params]. The call keeps that, which lowering cannot find again.
 */
IrType TypeResolver::memberResult(const ExprMethodCall& expr, const TypeRef& ref, const IrType& declared, const IrTypeNamed& receiver,
                                  const OrderedSet<std::string>& params, const Bindings& found) {
    TypeRef& kept = const_cast<ExprMethodCall&>(expr).boundResult;
    kept = TypeRef{};
    if (!ref || params.empty() || !mentionsOwnTypeParameter(ref, params)) return declared;
    OrderedMap<std::string, TypeRef> types = receiverTypes(receiver, params);
    TypeRefNamed any;
    any.name = "Any";
    for (const std::string& name : params) {
        const std::vector<TypeRef>* bound = found.get(name);
        types.set(name, bound && bound->size() == 1 && bound->front() ? bound->front() : TypeRef(make(arena, TypeRefNamed(any))));
    }
    kept = substituteMemberType(arena, ref, types);
    return seenHere(IrTypes::resolve(arena, kept));
}

/**
 * `Maybe.Some(3)`: a case of variant enum [slot], built from [expr]'s arguments for its [payloads]. A generic enum is
 * the one the place it lands in expects, or else the one its arguments make it, as a generic pack is: `Maybe<Int>`.
 */
IrType TypeResolver::resolveCase(const ExprMethodCall& expr, const std::string& slot, const std::vector<IrType>& payloads) {
    TypeRef& kept = const_cast<ExprMethodCall&>(expr).boundResult;
    kept = TypeRef{};
    if (expr.args.size() != payloads.size()) {
        errors.push_back("line " + str(expr.line) + ": '" + expr.name + "' expects " + str((long long)payloads.size()) + " payload args, got " +
                         str((long long)expr.args.size()));
        return IrType{};
    }
    IrTypeNamed built{table.canonicalTypeName(slot)};
    const TopLevelSlot* declaration = slotDeclaration(built.name);
    const SlotVariant* declared = slotCase(slot, expr.name);
    OrderedSet<std::string> params;
    for (size_t i = 0; declaration && i < declaration->typeParams.size(); i++) params.add(declaration->typeParams[i]);
    Bindings bindings;
    auto expected = expectedCases.find(&expr);
    const IrTypeNamed* stated = expected == expectedCases.end() ? nullptr : irAs<IrTypeNamed>(expected->second);
    for (size_t i = 0; stated && i < params.size() && i < stated->args.size(); i++) {
        if (!irIs<IrTypeAny>(stated->args[i])) bindings.set(declaration->typeParams[i], {typeRefOf(arena, stated->args[i])});
    }
    auto written = [&](size_t i) { return declared && i < declared->payloadTypes.size() ? declared->payloadTypes[i] : TypeRef{}; };
    // What payload [i] is once the enum's type arguments are known; its declared type until then.
    auto payload = [&](size_t i) -> IrType {
        if (params.empty() || !written(i) || mentionsUnbound(written(i), params, bindings)) return payloads[i];
        return IrTypes::resolve(arena, substituteTypeParams(written(i), bindings));
    };
    std::vector<IrType> given(expr.args.size());
    for (size_t i = 0; i < expr.args.size(); i++) {
        given[i] = resolveContextualArgument(expr.args[i], payload(i));
        if (!given[i]) return IrType{};
        // A payload owns what it holds, as a pack's field does, so a
        // place given to one is given away with `take` or copied with
        // `.clone()`; a payload declared `T&` or `T!` only borrows it.
        if (!written(i) || !lentOrNone(written(i))) checkByValueTransfer(expr.args[i], given[i], expr.line, true);
        else borrowingFields[&expr].push_back({"__" + str((long long)i), expr.args[i]});
    }
    builtCases.insert(&expr);
    // Arguments typed on their own go first, so a literal does not decide what a typed one says.
    for (bool literals : {false, true}) {
        for (size_t i = 0; !params.empty() && i < expr.args.size(); i++) {
            if (isUntypedLiteral(expr.args[i]) != literals || !written(i)) continue;
            // `Has(T?)` given an `Int` holds an `Int?`.
            const TypeRefNullable* optional = as<TypeRefNullable>(written(i));
            unifyTypeArguments(optional && !irIs<IrTypeNullable>(given[i]) ? optional->inner : written(i), given[i], params, bindings);
        }
    }
    for (size_t i = 0; i < expr.args.size(); i++) {
        IrType type = payload(i);
        // Generic code holds what its own type parameter names erased: neither side names a type to compare yet.
        if (!params.empty() && namesTypeParameter(type)) continue;
        // `Shape.Circle(2.0)` - an unsuffixed literal takes the
        // payload's width, as it does a field's or a parameter's.
        IrType at = adoptLiteralType(expr.args[i], given[i], type);
        if (!isCompatible(type, at)) {
            errors.push_back("line " + str(expr.line) + ": payload " + str((long long)i + 1) + " of '" + expr.name + "': expected " + shown(type) + ", got " +
                             shown(at));
        }
    }
    for (const std::string& param : params) {
        const std::vector<TypeRef>* bound = bindings.get(param);
        // Left unstated when one could not be told, rather than guessed. In generic code a copy for the concrete types tells.
        if (!bound || bound->size() != 1 || !bound->front()) {
            noteComputed();
            return make(arena, IrTypeNamed{built.name});
        }
        built.args.push_back(IrTypes::resolve(arena, bound->front()));
    }
    IrType type = make(arena, std::move(built));
    if (!params.empty()) kept = typeRefOf(arena, type);
    noteErasedCase(type);
    return type;
}

/**
 * What payload [i] of [declared], a case of [declaration], is in a value of [type]: the enum's type parameters are what
 * the value's type says, or [stated], the type the value is declared with, whose `T` is the code's own.
 */
TypeRef TypeResolver::payloadIn(const TopLevelSlot& declaration, const SlotVariant& declared, size_t i, const IrTypeNamed& type, const TypeRef& stated) {
    const TypeRef whole = unborrowed(stated);
    const TypeRefNullable* optional = as<TypeRefNullable>(whole);
    const TypeRefNamed* named = as<TypeRefNamed>(optional ? optional->inner : whole);
    if (named && (table.canonicalTypeName(named->name) != type.name || named->args.size() != type.args.size())) named = nullptr;
    Bindings arguments;
    for (size_t p = 0; p < declaration.typeParams.size() && p < type.args.size(); p++) {
        arguments.set(declaration.typeParams[p], {named ? named->args[p] : typeRefOf(arena, type.args[p])});
    }
    return substituteTypeParams(declared.payloadTypes[i], arguments);
}

/** Generic code builds, takes apart, copies or compares a value of [type]: a variant enum of its own `T` holds what only the concrete type can tell. */
void TypeResolver::noteErasedCase(const IrType& type) {
    const IrTypeNullable* optional = irAs<IrTypeNullable>(type);
    const IrTypeNamed* named = irAs<IrTypeNamed>(optional ? optional->inner : type);
    if (!named || !table.lookupSlot(named->name)) return;
    if (std::any_of(named->args.begin(), named->args.end(), [&](const IrType& a) { return irIs<IrTypeAny>(a) || namesTypeParameter(a); })) noteComputed();
}

/** Whether [ref] is written in terms of one of [typeParams]. */
bool TypeResolver::mentionsOwnTypeParameter(const TypeRef& ref, const OrderedSet<std::string>& typeParams) {
    static const Bindings none;
    return mentionsUnbound(ref, typeParams, none);
}

/**
 * A generic member's arguments, checked against its parameters as the call binds them and with a plain call's
 * message, as a generic function's are: `h.twice(1.5, power)` against `n: Int`. Only a parameter written in the
 * member's own [typeParams] is checked here; the call checks the others by their declared type. [bindings] holds
 * what the receiver binds; written type arguments come next, then arguments typed on their own, then literals.
 */
TypeResolver::Bindings TypeResolver::checkGenericMemberArguments(const std::string& name, const OrderedSet<std::string>& typeParams,
                                                                 const std::vector<TypeRef>& typeArgs, Bindings bindings,
                                                                 const std::vector<TypeRef>& paramRefs, const std::vector<Expr>& args,
                                                                 const std::vector<IrType>& argTypes, int32_t line) {
    size_t index = 0;
    for (const std::string& param : typeParams) {
        if (index < typeArgs.size() && !isHole(typeArgs[index])) bindings.set(param, {typeArgs[index]});
        index++;
    }
    size_t count = std::min({args.size(), paramRefs.size(), argTypes.size()});
    for (bool literalsToo : {false, true}) {
        for (size_t i = 0; i < count; i++) {
            if (!args[i] || !paramRefs[i] || !argTypes[i] || isUntypedLiteral(args[i]) != literalsToo) continue;
            unifyTypeArguments(paramRefs[i], argTypes[i], typeParams, bindings);
        }
    }
    for (size_t i = 0; i < count; i++) {
        if (!args[i] || !paramRefs[i] || !argTypes[i]) continue;
        if (!mentionsOwnTypeParameter(paramRefs[i], typeParams) || mentionsUnbound(paramRefs[i], typeParams, bindings)) continue;
        IrType expected = IrTypes::resolve(arena, substituteTypeParams(paramRefs[i], bindings));
        // Inside generic code a binding can itself be a type parameter, which
        // the argument holds erased: neither side names a type to compare yet.
        if (namesTypeParameter(expected)) continue;
        if (!isCompatible(expected, adoptLiteralType(args[i], argTypes[i], expected))) {
            errors.push_back("line " + str(line) + ": arg " + str((long long)i + 1) + " of '" + name + "': expected " + shown(expected) + ", got " +
                             shown(argTypes[i]));
        }
    }
    return bindings;
}

}  // namespace azora
