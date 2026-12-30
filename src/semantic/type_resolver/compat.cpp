// TypeResolver: : assignability
// (isCompatible), type-argument agreement and unification, subscripts, the
// join of two branches, numeric promotion, in-place operators, equality and
// the type of a binary operation.
#include "semantic/type_resolver.h"

#include "base/collections.h"
#include "base/text.h"
#include "ir/mangling.h"
#include "semantic/comparison_dispatch.h"
#include "semantic/member_types.h"
#include "semantic/type_function_evaluator.h"

#include <algorithm>
#include <unordered_set>

namespace azora {

namespace {

/** True for `Nothing?`: the type of `null`. */
bool isNullType(const IrType& type) {
    const IrTypeNullable* nullable = irAs<IrTypeNullable>(type);
    return nullable && irIs<IrTypeNothing>(nullable->inner);
}

bool isAnyType(const IrType& type) { return irIs<IrTypeAny>(type); }

}  // namespace

bool TypeResolver::isCompatible(const IrType& declared, const IrType& actual) {
    // Nullable values may reach an erased Any position (for example println),
    // but cannot satisfy a non-null primitive or generic T. Null is the
    // nullable bottom value. Raw pointers retain their null representation for
    // FFI and uninitialized backing storage.
    if (isNullType(actual)) return irIs<IrTypeNullable>(declared) || irIs<IrTypePointer>(declared) || isAnyType(declared);
    if (irIs<IrTypeNullable>(actual) && !irIs<IrTypeNullable>(declared) && !isAnyType(declared)) return false;
    // Identity ignores type arguments, so storage can stay erased (IrNode's
    // `Named`); what may be stored where is still decided by them.
    if (typeArgumentsConflict(declared, actual)) return false;
    const IrTypePointer* declaredPointer = irAs<IrTypePointer>(declared);
    const IrTypePointer* actualPointer = irAs<IrTypePointer>(actual);
    if (declaredPointer && actualPointer && (bool)declaredPointer->stored != (bool)actualPointer->stored) mixesBuffers = true;
    if (irEquals(declared, actual)) return true;
    // A readonly view may discard write capability. Pointees remain invariant:
    // recursively weakening nested pointers would let a caller store a readonly
    // pointer into a slot that promises a mutable one.
    if (declaredPointer && actualPointer) {
        return (!declaredPointer->mutable_ || actualPointer->mutable_) && irEquals(declaredPointer->inner, actualPointer->inner) &&
               !typeArgumentsConflict(declaredPointer->inner, actualPointer->inner);
    }
    // `Nothing` is the uninhabited bottom type. An expression with this type
    // never produces a value, so it is valid in every value position without
    // converting into or pretending to contain the destination. The direction
    // is intentional: no ordinary value is assignable *to* Nothing.
    if (irIs<IrTypeNothing>(actual)) return true;
    // In particular, the erased `Any` used internally for a null literal must
    // not leak through the general Any compatibility rule below.
    // `Nothing` is non-null; only `Nothing?` contains null.
    if (irIs<IrTypeNothing>(declared)) return false;
    // `Array<T>` against `Array<Int>`, where `T` is a type parameter nothing
    // bound. A generic function with no arguments has nothing to infer from -
    // `emptyArray<T>()` is the whole point of being empty - so the position it
    // is used in is what decides, and an unbound parameter unifies with
    // whatever is expected there.
    const IrTypeArray* declaredArray = irAs<IrTypeArray>(declared);
    const IrTypeArray* actualArray = irAs<IrTypeArray>(actual);
    if (declaredArray && actualArray && isUnboundTypeParam(actualArray->element)) return true;
    // The same for `T?`, which a function returning one may hand on from another.
    const IrTypeNullable* declaredNullable = irAs<IrTypeNullable>(declared);
    const IrTypeNullable* actualNullable = irAs<IrTypeNullable>(actual);
    if (declaredNullable && actualNullable && isUnboundTypeParam(actualNullable->inner)) return true;
    const IrTypeNamed* declaredNamed = irAs<IrTypeNamed>(declared);
    const IrTypeNamed* actualNamed = irAs<IrTypeNamed>(actual);
    if (declaredNamed && actualNamed && declaredNamed->name == actualNamed->name && declaredNamed->args.size() == actualNamed->args.size() &&
        !actualNamed->args.empty() &&
        std::any_of(actualNamed->args.begin(), actualNamed->args.end(), [&](const IrType& a) { return isUnboundTypeParam(a); })) {
        for (size_t i = 0; i < declaredNamed->args.size(); i++) {
            if (!isUnboundTypeParam(actualNamed->args[i]) && !isCompatible(declaredNamed->args[i], actualNamed->args[i])) return false;
        }
        return true;
    }
    // `escaping` and `inline` describe the *position*, not the value: a block
    // has no opinion about whether it will be kept or substituted, and it is
    // the parameter that says so. Comparing them would reject every block
    // written for such a position, which is the only way one is supplied.
    const IrTypeFunction* declaredFunction = irAs<IrTypeFunction>(declared);
    const IrTypeFunction* actualFunction = irAs<IrTypeFunction>(actual);
    if (declaredFunction && actualFunction &&
        (declaredFunction->isEscaping != actualFunction->isEscaping || declaredFunction->isInline != actualFunction->isInline)) {
        IrTypeFunction d = *declaredFunction;
        d.isEscaping = false;
        d.isInline = false;
        IrTypeFunction a = *actualFunction;
        a.isEscaping = false;
        a.isInline = false;
        return isCompatible(make(arena, std::move(d)), make(arena, std::move(a)));
    }
    // `react (…) -> R` says the callable *may* use reactive state, so a plain
    // callable satisfies it: a block that reads no `remember` is a valid
    // reactive block. The converse does not hold - a reactive callable cannot
    // be passed where a plain one is wanted, because the caller would run it
    // outside any owner.
    if (declaredFunction && actualFunction && declaredFunction->kind != actualFunction->kind &&
        accepts(declaredFunction->kind, actualFunction->kind)) {
        IrTypeFunction d = *declaredFunction;
        d.kind = actualFunction->kind;
        return isCompatible(make(arena, std::move(d)), actual);
    }
    if (declaredFunction && actualFunction) {
        const IrTypeFunction& d = *declaredFunction;
        const IrTypeFunction& a = *actualFunction;
        if (d.kind != a.kind || d.variadic != a.variadic || d.params.size() != a.params.size() || d.receivers.size() != a.receivers.size()) {
            return false;
        }
        // A caller and a closure must agree on who owns each argument and who may change it.
        if (d.exclusive.items != a.exclusive.items || d.shared.items != a.shared.items) return false;
        for (size_t i = 0; i < d.params.size(); i++) {
            if (!irEquals(d.params[i], a.params[i]) || typeArgumentsConflict(d.params[i], a.params[i])) return false;
        }
        for (size_t i = 0; i < d.receivers.size(); i++) {
            if (!irEquals(d.receivers[i], a.receivers[i]) || typeArgumentsConflict(d.receivers[i], a.receivers[i])) return false;
        }
        return isCompatible(d.ret, a.ret);
    }
    // An unsized array slot (`[T]`) accepts any sized array of the same element
    // (`Array<T, N>`); a sized slot still requires an exact-size match (handled
    // by the `==` check above).
    if (declaredArray && actualArray && isCompatible(declaredArray->element, actualArray->element) &&
        (!declaredArray->size || declaredArray->size == actualArray->size)) {
        return true;
    }
    // An enum value (Named, known enum) is usable wherever a String is expected.
    if (irIs<IrTypeString>(declared) && actualNamed && table.lookupEnum(actualNamed->name)) return true;
    // Node upcast: a child node is compatible with its parent (walk the parent chain).
    if (declaredNamed && actualNamed && actualNamed->name == declaredNamed->name) return true;
    // Spec conformance: a pack that implements a spec is usable wherever that
    // spec type is expected (e.g. returning `ArrayList<T>` for `List<T>`, just
    // as a class implementing an interface is returned as the interface), and
    // so is a value of a spec that refines it.
    if (declaredNamed && actualNamed && table.lookupSpec(declaredNamed->name) && conformsAsSpec(*declaredNamed, *actualNamed)) return true;
    // null (Any) is compatible with any Nullable type
    if (isAnyType(actual) && declaredNullable) return true;
    // non-nullable is compatible with its nullable version
    if (declaredNullable && irEquals(declaredNullable->inner, actual)) return true;
    // A pack that implements a spec, where there may be a value of that spec, or none
    if (declaredNullable && actualNamed && irIs<IrTypeNamed>(declaredNullable->inner)) return isCompatible(declaredNullable->inner, actual);
    // `[1, 2]` where there may be an array of any length, or none
    if (declaredNullable && actualArray && irIs<IrTypeArray>(declaredNullable->inner)) return isCompatible(declaredNullable->inner, actual);
    // Any is compatible with anything
    if (isAnyType(declared) || isAnyType(actual)) return true;
    // A value of type T is assignable to a `Var<…>` (Variant) when T is one of its alternatives.
    if (const IrTypeVariant* variant = irAs<IrTypeVariant>(declared)) {
        for (const IrType& element : variant->elements) {
            if (irEquals(element, actual)) return true;
        }
    }
    return false;
}

bool TypeResolver::typeArgumentsConflict(const IrType& declared, const IrType& actual) {
    const IrTypeNamed* declaredNamed = irAs<IrTypeNamed>(declared);
    const IrTypeNamed* actualNamed = irAs<IrTypeNamed>(actual);
    if (declaredNamed && actualNamed) {
        if (declaredNamed->name != actualNamed->name || declaredNamed->args.empty() || actualNamed->args.empty()) return false;
        if (declaredNamed->args.size() != actualNamed->args.size()) return true;
        for (size_t i = 0; i < declaredNamed->args.size(); i++) {
            if (!typeArgumentsAgree(declaredNamed->args[i], actualNamed->args[i])) return true;
        }
        return false;
    }
    const IrTypeNullable* declaredNullable = irAs<IrTypeNullable>(declared);
    const IrTypeNullable* actualNullable = irAs<IrTypeNullable>(actual);
    if (declaredNullable && actualNullable) return typeArgumentsConflict(declaredNullable->inner, actualNullable->inner);
    if (declaredNullable) return typeArgumentsConflict(declaredNullable->inner, actual);
    if (irIs<IrTypeArray>(declared) && irIs<IrTypeArray>(actual)) {
        // A write through an array parameter must preserve who owns each element.
        const IrTypeArray& d = irCast<IrTypeArray>(declared);
        const IrTypeArray& a = irCast<IrTypeArray>(actual);
        return d.lent != a.lent || typeArgumentsConflict(d.element, a.element);
    }
    if (irIs<IrTypePointer>(declared) && irIs<IrTypePointer>(actual)) {
        return typeArgumentsConflict(irCast<IrTypePointer>(declared).inner, irCast<IrTypePointer>(actual).inner);
    }
    if (irIs<IrTypeTuple>(declared) && irIs<IrTypeTuple>(actual)) {
        const IrTypeTuple& d = irCast<IrTypeTuple>(declared);
        const IrTypeTuple& a = irCast<IrTypeTuple>(actual);
        if (d.elements.size() != a.elements.size()) return false;
        for (size_t i = 0; i < d.elements.size(); i++) {
            if (typeArgumentsConflict(d.elements[i], a.elements[i])) return true;
        }
        return false;
    }
    if (irIs<IrTypeFunction>(declared) && irIs<IrTypeFunction>(actual)) {
        const IrTypeFunction& d = irCast<IrTypeFunction>(declared);
        const IrTypeFunction& a = irCast<IrTypeFunction>(actual);
        if (d.params.size() != a.params.size()) return false;
        for (size_t i = 0; i < d.params.size(); i++) {
            if (typeArgumentsConflict(d.params[i], a.params[i])) return true;
        }
        return typeArgumentsConflict(d.ret, a.ret);
    }
    return false;
}

void TypeResolver::unifyTypeArguments(const TypeRef& pattern, const IrType& actual, const OrderedSet<std::string>& params, Bindings& bindings) {
    auto bind = [&](const std::string& name) {
        if (isAnyType(actual) || isUnboundTypeParam(actual)) return;
        bindings.getOrPut(name, {typeRefOf(arena, actual)});
    };
    switch (pattern.kind()) {
        case TypeRefKind::Named: {
            const TypeRefNamed& named = cast<TypeRefNamed>(pattern);
            if (named.args.empty() && params.contains(named.name)) {
                bind(named.name);
            } else if (named.args.empty()) {
                // nothing to bind
            } else if (const IrTypeNamed* actualNamed = irAs<IrTypeNamed>(actual)) {
                const IrTypeNamed* seenAs = sameTypeName(named.name, actualNamed->name) ? actualNamed : seenAsSpec(*actualNamed, named.name);
                if (seenAs) {
                    for (size_t i = 0; i < seenAs->args.size() && i < named.args.size(); i++) unifyTypeArguments(named.args[i], seenAs->args[i], params, bindings);
                }
            } else if (irIs<IrTypeArray>(actual) && named.name == Intrinsics::ARRAY) {
                unifyTypeArguments(named.args.front(), irCast<IrTypeArray>(actual).element, params, bindings);
            } else if (irIs<IrTypeTask>(actual) && named.name == "Task") {
                unifyTypeArguments(named.args.front(), irCast<IrTypeTask>(actual).result, params, bindings);
            } else if (irIs<IrTypeTuple>(actual) && named.name == "Tuple" && named.args.size() == irCast<IrTypeTuple>(actual).elements.size()) {
                const IrTypeTuple& tuple = irCast<IrTypeTuple>(actual);
                for (size_t i = 0; i < named.args.size(); i++) unifyTypeArguments(named.args[i], tuple.elements[i], params, bindings);
            }
            break;
        }
        case TypeRefKind::Array:
            if (const IrTypeArray* array = irAs<IrTypeArray>(actual)) unifyTypeArguments(cast<TypeRefArray>(pattern).element, array->element, params, bindings);
            break;
        case TypeRefKind::Nullable: {
            const IrTypeNullable* nullable = irAs<IrTypeNullable>(actual);
            unifyTypeArguments(cast<TypeRefNullable>(pattern).inner, nullable ? nullable->inner : actual, params, bindings);
            break;
        }
        case TypeRefKind::Reference: unifyTypeArguments(cast<TypeRefReference>(pattern).inner, actual, params, bindings); break;
        case TypeRefKind::Pointer:
            if (const IrTypePointer* pointer = irAs<IrTypePointer>(actual)) unifyTypeArguments(cast<TypeRefPointer>(pattern).inner, pointer->inner, params, bindings);
            break;
        case TypeRefKind::Tuple: {
            const TypeRefTuple& tuple = cast<TypeRefTuple>(pattern);
            const IrTypeTuple* actualTuple = irAs<IrTypeTuple>(actual);
            if (actualTuple && actualTuple->elements.size() == tuple.elements.size()) {
                for (size_t i = 0; i < tuple.elements.size(); i++) unifyTypeArguments(tuple.elements[i], actualTuple->elements[i], params, bindings);
            }
            break;
        }
        case TypeRefKind::Map:
            if (const IrTypeMap* map = irAs<IrTypeMap>(actual)) {
                unifyTypeArguments(cast<TypeRefMap>(pattern).key, map->key, params, bindings);
                unifyTypeArguments(cast<TypeRefMap>(pattern).value, map->value, params, bindings);
            }
            break;
        case TypeRefKind::Set:
            if (const IrTypeSet* set = irAs<IrTypeSet>(actual)) unifyTypeArguments(cast<TypeRefSet>(pattern).element, set->element, params, bindings);
            break;
        case TypeRefKind::Function: {
            const TypeRefFunction& function = cast<TypeRefFunction>(pattern);
            const IrTypeFunction* actualFunction = irAs<IrTypeFunction>(actual);
            if (actualFunction && actualFunction->params.size() == function.params.size()) {
                for (size_t i = 0; i < function.params.size(); i++) unifyTypeArguments(function.params[i], actualFunction->params[i], params, bindings);
                unifyTypeArguments(function.ret, actualFunction->ret, params, bindings);
            }
            break;
        }
        case TypeRefKind::Failable: unifyTypeArguments(cast<TypeRefFailable>(pattern).ok, actual, params, bindings); break;
        case TypeRefKind::Const: break;
        case TypeRefKind::None: failCast("TypeRef");
    }
}

bool TypeResolver::mentionsUnbound(const TypeRef& ref, const OrderedSet<std::string>& params, const Bindings& bindings) {
    bool unbound = false;
    std::function<void(const TypeRef&)> visit = [&](const TypeRef& type) {
        switch (type.kind()) {
            case TypeRefKind::Named: {
                const TypeRefNamed& named = cast<TypeRefNamed>(type);
                if (named.args.empty() && params.contains(named.name)) {
                    const std::vector<TypeRef>* bound = bindings.get(named.name);
                    if (!bound || bound->size() != 1 || !bound->front()) unbound = true;
                }
                for (const TypeRef& arg : named.args) visit(arg);
                break;
            }
            case TypeRefKind::Array: visit(cast<TypeRefArray>(type).element); break;
            case TypeRefKind::Nullable: visit(cast<TypeRefNullable>(type).inner); break;
            case TypeRefKind::Reference: visit(cast<TypeRefReference>(type).inner); break;
            case TypeRefKind::Pointer: visit(cast<TypeRefPointer>(type).inner); break;
            case TypeRefKind::Tuple:
                for (const TypeRef& element : cast<TypeRefTuple>(type).elements) visit(element);
                break;
            case TypeRefKind::Map:
                visit(cast<TypeRefMap>(type).key);
                visit(cast<TypeRefMap>(type).value);
                break;
            case TypeRefKind::Set: visit(cast<TypeRefSet>(type).element); break;
            case TypeRefKind::Function: {
                const TypeRefFunction& function = cast<TypeRefFunction>(type);
                for (const TypeRef& p : function.params) visit(p);
                visit(function.ret);
                for (const TypeRef& r : function.receivers) visit(r);
                break;
            }
            case TypeRefKind::Failable: visit(cast<TypeRefFailable>(type).ok); break;
            case TypeRefKind::Const: break;
            case TypeRefKind::None: failCast("TypeRef");
        }
    };
    visit(ref);
    return unbound;
}

bool TypeResolver::namesTypeParameter(const IrType& type) {
    auto any = [&](const std::vector<IrType>& types) {
        return std::any_of(types.begin(), types.end(), [&](const IrType& t) { return namesTypeParameter(t); });
    };
    switch (type.kind()) {
        case IrTypeKind::Named: return isUnboundTypeParam(type) || any(irCast<IrTypeNamed>(type).args);
        case IrTypeKind::Array: return namesTypeParameter(irCast<IrTypeArray>(type).element);
        case IrTypeKind::Nullable: return namesTypeParameter(irCast<IrTypeNullable>(type).inner);
        case IrTypeKind::Pointer: return namesTypeParameter(irCast<IrTypePointer>(type).inner);
        case IrTypeKind::Tuple: return any(irCast<IrTypeTuple>(type).elements);
        case IrTypeKind::Map: return namesTypeParameter(irCast<IrTypeMap>(type).key) || namesTypeParameter(irCast<IrTypeMap>(type).value);
        case IrTypeKind::Set: return namesTypeParameter(irCast<IrTypeSet>(type).element);
        case IrTypeKind::Function: {
            const IrTypeFunction& function = irCast<IrTypeFunction>(type);
            return any(function.params) || namesTypeParameter(function.ret) || any(function.receivers);
        }
        case IrTypeKind::Task: return namesTypeParameter(irCast<IrTypeTask>(type).result);
        case IrTypeKind::Variant: return any(irCast<IrTypeVariant>(type).elements);
        default: return false;
    }
}

TypeRef TypeResolver::substituteTypeParams(const TypeRef& ref, const Bindings& bindings) {
    static const std::vector<TypeFunctionDecl> none;
    return TypeFunctionEvaluator::resolve(arena, ref, program ? program->typeFunctions : none, bindings);
}

bool TypeResolver::sameTypeName(const std::string& written, const std::string& resolved) {
    return written == resolved || table.canonicalTypeName(written) == resolved;
}

const IrTypeNamed* TypeResolver::seenAsSpec(const IrTypeNamed& actual, const std::string& spec) {
    std::string canonical = table.canonicalTypeName(spec);
    if (!table.lookupSpec(canonical)) return nullptr;
    if (table.lookupSpec(actual.name)) {
        std::unordered_set<std::string> seen;
        return asAncestorSpec(arena, table, actual, canonical, seen);
    }
    for (const TraitConformance& conformance : table.allConformances()) {
        if (conformance.typeName != actual.name || conformance.contractName != canonical) continue;
        if (conformance.condition && !unmetCondition(actual, canonical).empty()) continue;
        if (const IrTypeNamed* seenAs = conformedSpec(arena, actual, conformance)) return seenAs;
    }
    return nullptr;
}

IrType TypeResolver::subscriptArgument(const Expr& operand, const IrType& expected, const IrType& owner, int32_t line,
                                       const std::string& role /*= "index"*/, IrType resolved) {
    if (!resolved) seedExpectedValue(operand, expected);
    IrType actual = resolved ? resolved : resolveExpr(operand);
    if (!actual) return IrType{};
    if (!expected) return actual;
    if (!isCompatible(expected, adoptLiteralType(operand, actual, expected))) {
        errors.push_back("line " + str(line) + ": the " + role + " of a '" + shown(owner) + "' subscript must be " + shown(expected) + ", got " +
                         shown(actual));
        return IrType{};
    }
    return actual;
}

// Only a satisfied conditional implementation can supply a dynamic view.
// Keep the failing conjunct so callers can explain the rejected conversion.
std::string TypeResolver::unmetCondition(const IrTypeNamed& actual, const std::string& spec) {
    for (const TraitConformance& way : table.allConformances()) {
        if (way.typeName != actual.name || way.contractName != spec || !way.condition) continue;
        if (actual.args.size() != way.implTypeParams.size()) return "missing type arguments";
        std::vector<TypeRef> arguments;
        for (const auto& arg : actual.args) arguments.push_back(typeRefOf(arena, arg));
        auto bindings = ConstraintEvaluator::bindingsFor(arena, way.implTypeParams, std::nullopt, arguments);
        auto checked = ConstraintEvaluator::evaluate(arena, way.condition, bindings, &table, assumedTypeParams());
        if (checked.kind != ConstraintEvaluator::Outcome::Kind::Satisfied) {
            return checked.text.empty() ? "the implementation's bound is not satisfied" : checked.text;
        }
    }
    return {};
}

std::string TypeResolver::conformanceNote(const IrType& expected, const IrType& actual) {
    const auto* spec = irAs<IrTypeNamed>(expected);
    const auto* pack = irAs<IrTypeNamed>(actual);
    if (!spec || !pack) return {};
    std::string reason = unmetCondition(*pack, spec->name);
    return reason.empty() ? "" : " - conditional implementation of '" + spec->name + "' requires " + reason;
}

bool TypeResolver::conformsAsSpec(const IrTypeNamed& declared, const IrTypeNamed& actual) {
    IrType declaredType = const_cast<IrTypeNamed*>(&declared);
    if (table.lookupSpec(actual.name)) {
        if (!contains(table.specAndAncestors(actual.name), declared.name)) return false;
        std::unordered_set<std::string> seen;
        const IrTypeNamed* seenAs = asAncestorSpec(arena, table, actual, declared.name, seen);
        if (!seenAs) return true;
        return !typeArgumentsConflict(declaredType, const_cast<IrTypeNamed*>(seenAs));
    }
    for (const TraitConformance& way : table.allConformances()) {
        if (way.typeName != actual.name || way.contractName != declared.name) continue;
        if (way.condition && !unmetCondition(actual, declared.name).empty()) continue;
        const IrTypeNamed* seenAs = conformedSpec(arena, actual, way);
        if (seenAs && typeArgumentsConflict(declaredType, const_cast<IrTypeNamed*>(seenAs))) continue;
        if (way.condition) table.conditionalViews.insert(actual.name + "." + declared.name);
        return true;
    }
    return false;
}

bool TypeResolver::typeArgumentsAgree(const IrType& declared, const IrType& actual) {
    if (isAnyType(declared) || isAnyType(actual)) return true;
    if (isUnboundTypeParam(declared) || isUnboundTypeParam(actual)) return true;
    if (typeArgumentsConflict(declared, actual)) return false;
    const IrTypeNullable* declaredNullable = irAs<IrTypeNullable>(declared);
    const IrTypeNullable* actualNullable = irAs<IrTypeNullable>(actual);
    if (declaredNullable && actualNullable) return typeArgumentsAgree(declaredNullable->inner, actualNullable->inner);
    const IrTypeArray* declaredArray = irAs<IrTypeArray>(declared);
    const IrTypeArray* actualArray = irAs<IrTypeArray>(actual);
    if (declaredArray && actualArray) {
        return typeArgumentsAgree(declaredArray->element, actualArray->element) &&
               (!declaredArray->size || !actualArray->size || declaredArray->size == actualArray->size);
    }
    return irEquals(declared, actual);
}

IrType TypeResolver::literalAdopting(const Expr& branch, const IrType& type, const IrType& other) {
    if ((isUntypedReal(branch) || isUntypedIntLiteral(branch)) && IrTypes::isFloat(other)) return other;
    if (isUntypedIntLiteral(branch) && IrTypes::isInteger(other) && IrTypes::isInteger(type)) return other;
    return type;
}

IrType TypeResolver::joinExpressionTypes(const IrType& first, const IrType& second, int32_t line, const std::string& construct) {
    if (irIs<IrTypeNothing>(first)) return second;
    if (irIs<IrTypeNothing>(second)) return first;
    if (isNullType(first)) return irIs<IrTypeNullable>(second) ? second : IrType(make(arena, IrTypeNullable{second}));
    if (isNullType(second)) return irIs<IrTypeNullable>(first) ? first : IrType(make(arena, IrTypeNullable{first}));
    // An integer arm widens to the real arm's type in either order.
    if (IrTypes::isInteger(first) && IrTypes::isFloat(second)) return second;
    if (IrTypes::isFloat(first) && IrTypes::isInteger(second)) return first;
    if (isCompatible(first, second)) return first;
    if (isCompatible(second, first)) return second;
    // Once the branches meet, a single tuple type decides which parts to destroy.
    auto tuple = [](const IrType& type) {
        const IrTypeNullable* optional = irAs<IrTypeNullable>(type);
        return irIs<IrTypeTuple>(optional ? optional->inner : type);
    };
    if (tuple(first) && tuple(second)) {
        errors.push_back("line " + str(line) + ": incompatible tuple types in '" + construct + "': " + shown(first) + " and " + shown(second));
    }
    return first;
}

/**
 * The type the branches of [choice], of types [first] and [second], meet at.
 * Two different packs are one value only as a spec both implement, and the
 * place the value lands in must name it, as it must for a literal's elements
 * (GTC DIP §5.6; Generics DIP §9.3): each branch is then seen as that spec.
 */
IrType TypeResolver::joinBranches(const ExprIfExpr& choice, const IrType& first, const IrType& second) {
    const IrTypeNamed* a = irAs<IrTypeNamed>(first);
    const IrTypeNamed* b = irAs<IrTypeNamed>(second);
    auto pack = [&](const IrTypeNamed* type) { return type && table.lookupStruct(type->name) && !table.lookupSpec(type->name); };
    auto packOrSpec = [&](const IrTypeNamed* type) { return pack(type) || (type && table.lookupSpec(type->name)); };
    // A pack and a spec, or two packs: each branch may be seen as a spec.
    if (!packOrSpec(a) || !packOrSpec(b) || a->name == b->name || (!pack(a) && !pack(b))) {
        return joinExpressionTypes(first, second, choice.line, "if");
    }
    IrType expected;
    if (auto found = expectedBranchTypes.find(&choice); found != expectedBranchTypes.end()) expected = found->second;
    if (const IrTypeNullable* nullable = irAs<IrTypeNullable>(expected)) expected = nullable->inner;
    const IrTypeNamed* spec = irAs<IrTypeNamed>(expected);
    bool specExpected = spec && table.lookupSpec(spec->name);
    if (specExpected && isCompatible(expected, first) && isCompatible(expected, second)) {
        table.defineBranchSpec(choice, expected);
        specBranchTypes[&choice] = {first, second};
        return expected;
    }
    if (!pack(a) || !pack(b)) return joinExpressionTypes(first, second, choice.line, "if");
    // A branch that is not the spec is the one the place reports.
    if (specExpected) return isCompatible(expected, first) ? second : first;
    errors.push_back("line " + str(choice.line) + ": one branch is a " + shown(first) + " and another a " + shown(second) +
                     " - different packs are one value only as a spec both implement, so the place the value goes must name it "
                     "(for example 'fin shape: Shape = if …')");
    return first;
}

IrType TypeResolver::promote(const IrType& a, const IrType& b) {
    if (irEquals(a, b)) return a;
    if (IrTypes::isFloat(a) || IrTypes::isFloat(b)) {
        // Float promotion: Float < Double < Quad
        if (irIs<IrTypeQuad>(a) || irIs<IrTypeQuad>(b)) return IrTypes::quad();
        if (irIs<IrTypeDouble>(a) || irIs<IrTypeDouble>(b)) return IrTypes::doubleType();
        return IrTypes::floatType();
    }
    // Preserve arbitrary widths; named widths are aliases, not an exhaustive set.
    int32_t ra;
    if (const IrTypeInteger* integer = irAs<IrTypeInteger>(a)) {
        ra = integer->bits;
    } else if (IrTypes::isInteger(a)) {
        ra = 64;
    } else {
        return IrType{};
    }
    int32_t rb;
    if (const IrTypeInteger* integer = irAs<IrTypeInteger>(b)) {
        rb = integer->bits;
    } else if (IrTypes::isInteger(b)) {
        rb = 64;
    } else {
        return IrType{};
    }
    return ra >= rb ? a : b;
}

std::optional<std::string> TypeResolver::operandKeyOf(const IrType& type) {
    if (const IrTypeNamed* named = irAs<IrTypeNamed>(type)) return named->name;
    if (const IrTypePointer* pointer = irAs<IrTypePointer>(type)) return operandKeyOf(pointer->inner);
    if (const IrTypeNullable* nullable = irAs<IrTypeNullable>(type)) return operandKeyOf(nullable->inner);
    return toString(type);
}

/**
 * `x = value` through an `x: T!` parameter writes the caller's place, so it
 * must be one the value fits: what is lent as a spec is some pack that
 * implements it, whose place holds no other.
 */
void TypeResolver::checkReplacedParameter(const StmtAssignment& stmt, const IrType& type) {
    if (irIs<IrTypeAny>(type)) noteComputed();
    const IrTypeNamed* named = irAs<IrTypeNamed>(type);
    if (!named || !table.lookupSpec(named->name)) return;
    errors.push_back("line " + str(stmt.line) + ": cannot replace '" + stmt.name + "' - it is some pack that implements '" + shown(type) +
                     "', and its place holds no other; change it through its members, or declare the parameter 'T!' where T: " + shown(type));
}

bool TypeResolver::resolvesInPlace(const std::optional<TokenType>& compoundOp, const Expr& desugared, const IrType& targetType) {
    if (!compoundOp) return false;
    const IrTypeNamed* named = irAs<IrTypeNamed>(targetType);
    if (!named) return false;
    const ExprBinary* binary = as<ExprBinary>(desugared);
    if (!binary) return false;
    std::optional<std::string> member = compoundAssignMemberName(*compoundOp);
    if (!member) return false;
    std::vector<ActiveBorrow> borrowedBefore = pendingBorrows;
    IrType operandType = resolveExpr(binary->right);
    if (!operandType || irIs<IrTypeNullable>(operandType)) return false;
    std::optional<std::string> mangled = table.lookupOperator(named->name, *member, operandKeyOf(operandType), literalOperandOf(binary->right));
    if (!mangled) return false;
    checkOperatorUse(*member, *mangled, operandType, binary->line, binary->right, targetType, binary->left);
    // `box += box` hands `oper+=` its receiver and its operand at once, as
    // any call with two arguments does.
    if (const FunctionSymbol* operation = table.lookupFunction(*mangled)) {
        std::vector<CallBorrow> borrows;
        if (std::optional<CallBorrow> borrow = callBorrow(binary->left, 0, *operation, true)) borrows.push_back(*borrow);
        if (std::optional<CallBorrow> borrow = callBorrow(binary->right, 1, *operation)) borrows.push_back(*borrow);
        checkCallBorrowsApart(borrows, *member, binary->line, borrowedBefore);
        callChanges(borrows, *member, binary->line);
    }
    return true;
}

std::optional<std::string> TypeResolver::compoundAssignMemberName(TokenType op) {
    switch (op) {
        case TokenType::PLUS: return "oper+=";
        case TokenType::MINUS: return "oper-=";
        case TokenType::STAR: return "oper*=";
        case TokenType::SLASH: return "oper/=";
        case TokenType::PERCENT: return "oper%=";
        case TokenType::AMP: return "oper&=";
        case TokenType::PIPE: return "oper|=";
        case TokenType::CARET: return "oper^=";
        case TokenType::SHIFT_LEFT: return "oper<<=";
        case TokenType::SHIFT_RIGHT: return "oper>>=";
        case TokenType::SHIFT_RIGHT_UNSIGNED: return "oper>>>=";
        default: return std::nullopt;
    }
}

bool TypeResolver::comparesEqual(const std::string& typeName) {
    if (table.lookupEnum(typeName)) return true;
    if (table.lookupSlot(typeName)) return true;
    // The member itself, not the conformance. An operator member of a spec is
    // optional (`SymbolCollector.isOperatorMember`), so `impl PartialEqual for
    // Vec2` with an empty body records the capability while supplying no `==`
    // - and accepting that here would put back the silent fallback this rule
    // exists to remove. Derivation generates a real member, so `derive Equal
    // for Vec2` still passes.
    if (table.lookupOperator(typeName, "oper==", std::nullopt)) return true;
    // A pack the resolver has never seen declared is not this rule's business.
    return !table.lookupStruct(typeName);
}

IrType TypeResolver::resolveBinaryType(TokenType op, const IrType& leftIn, const IrType& rightIn, int32_t line, const Expr& operand /*= Expr{}*/,
                                       const Expr& receiverExpr /*= Expr{}*/) {
    // Text concatenation renders an absent operand as "null".
    if (op == TokenType::PLUS && (irIs<IrTypeString>(leftIn) || irIs<IrTypeString>(rightIn)) &&
        (irIs<IrTypeNullable>(leftIn) || irIs<IrTypeNullable>(rightIn))) return IrTypes::string();
    // Check before overload lookup, which keys an operand by its underlying type.
    if (op != TokenType::EQUAL_EQUAL && op != TokenType::BANG_EQUAL &&
        (irIs<IrTypeNullable>(leftIn) || irIs<IrTypeNullable>(rightIn))) {
        errors.push_back("line " + str(line) + ": cannot apply '" + tokenTypeName(op) + "' to " + shown(leftIn) + " and " +
                         shown(rightIn) + " without unwrapping the optional");
        return IrType{};
    }
    // Lane-wise arithmetic on SIMD vectors.
    if (irIs<IrTypeVector>(leftIn) || irIs<IrTypeVector>(rightIn)) return resolveVectorBinary(op, leftIn, rightIn, line);
    std::string opName = tokenTypeName(op);
    // An operator may also be declared with a primitive on the left - `2 * vec`
    // is `impl oper* for Int` taking a Vec. Such an overload must name its
    // operand, so only the operand-keyed member is consulted: nothing here can
    // shadow the built-in arithmetic of `2 * 3`.
    if (!irIs<IrTypeNamed>(leftIn) && IrTypes::isNumeric(leftIn)) {
        if (std::optional<std::string> operName = operOverloadName(op)) {
            std::optional<std::string> key = operandKeyOf(rightIn);
            if (key && *key != toString(leftIn)) {
                if (std::optional<std::string> mangled = table.lookupMethod(toString(leftIn), *operName + "@" + *key)) {
                    // A `bridge` operator registers its name and no function: the built-in arithmetic below answers.
                    if (const FunctionSymbol* function = table.lookupFunction(*mangled)) {
                        checkOperatorUse(*operName, *mangled, rightIn, line, operand);
                        return function->returnType;
                    }
                }
                // `2.0 * v` with the operator on `Double`: the literal on the
                // left states no width, so it is read at the primitive that
                // declares the operator, as the lowerer reads it.
                if (std::optional<LiteralOperand> literal = literalOperandOf(receiverExpr)) {
                    if (auto found = table.lookupLiteralReceiverOperator(*operName, *key, *literal)) {
                        checkOperatorUse(*operName, found->second, rightIn, line, operand);
                        return table.lookupFunction(found->second)->returnType;
                    }
                }
            }
        }
    }
    // Operator overloading on user types.
    if (const IrTypeNamed* named = irAs<IrTypeNamed>(leftIn)) {
        // A declared operator wins; otherwise `<` `<=` `>` `>=` come from `<=>`
        // and `!=` from `==` (the comparison DIP, §5.4/§5.5). All the rewrites
        // answer Bool.
        if (std::optional<ComparisonPlan> plan = comparisonPlan(op, named->name, operandKeyOf(rightIn), table, literalOperandOf(operand))) {
            std::optional<std::string> operName = operOverloadName(op);
            checkOperatorUse(operName ? *operName : std::string("operator"), plan->mangled, rightIn, line, operand, leftIn, receiverExpr);
            if (plan->kind == ComparisonPlan::Kind::Direct) {
                const FunctionSymbol* function = table.lookupFunction(plan->mangled);
                return function ? instantiateMember(arena, table, *named, *function).returnType : IrType{};
            }
            return IrTypes::boolean();
        }
    }
    // Pointer arithmetic: Pointer(T) + Int -> Pointer(T), Pointer(T) - Int -> Pointer(T),
    // Pointer(T) - Pointer(T) -> Int, Pointer(T) ==/!= Pointer(T)|null -> Bool.
    if (irIs<IrTypePointer>(leftIn)) {
        if (op == TokenType::MINUS && irIs<IrTypePointer>(rightIn)) return IrTypes::intType();  // pointer distance
        if (op == TokenType::PLUS || op == TokenType::MINUS) {
            if (IrTypes::isInteger(rightIn)) return leftIn;
            errors.push_back("line " + str(line) + ": pointer arithmetic requires Int offset, got " + toString(rightIn));
            return IrType{};
        }
        if (op == TokenType::EQUAL_EQUAL || op == TokenType::BANG_EQUAL) {
            if (irIs<IrTypePointer>(rightIn) || isAnyType(rightIn) || isNullType(rightIn)) return IrTypes::boolean();
            errors.push_back("line " + str(line) + ": pointer comparison requires Pointer or null, got " + toString(rightIn));
            return IrType{};
        }
        errors.push_back("line " + str(line) + ": unsupported pointer operation '" + opName + "'");
        return IrType{};
    }
    if ((isAnyType(leftIn) || isNullType(leftIn)) && irIs<IrTypePointer>(rightIn) && (op == TokenType::EQUAL_EQUAL || op == TokenType::BANG_EQUAL)) {
        return IrTypes::boolean();
    }
    if (IrTypes::isInteger(leftIn) && irIs<IrTypePointer>(rightIn) && op == TokenType::PLUS) return rightIn;  // Int + Pointer -> Pointer
    IrType left = leftIn;
    IrType right = rightIn;
    auto cannotApply = [&]() -> IrType {
        errors.push_back("line " + str(line) + ": cannot apply '" + opName + "' to " + toString(left) + " and " + toString(right));
        return IrType{};
    };
    bool erased = isAnyType(left) || isAnyType(right);
    noteErasedCase(left);
    noteErasedCase(right);
    if (erased && op != TokenType::EQUAL_EQUAL && op != TokenType::BANG_EQUAL) noteComputed();
    switch (op) {
        case TokenType::PLUS:
            if (irIs<IrTypeString>(left) || irIs<IrTypeString>(right)) return IrTypes::string();
            if (IrTypes::isNumeric(left) && IrTypes::isNumeric(right)) return promote(left, right);
            if (isAnyType(left) || isAnyType(right)) return IrTypes::any();  // erased generics
            return cannotApply();
        case TokenType::STAR:
            if ((irIs<IrTypeString>(left) && irEquals(right, IrTypes::intType())) || (irEquals(left, IrTypes::intType()) && irIs<IrTypeString>(right))) {
                return IrTypes::string();
            }
            if (IrTypes::isNumeric(left) && IrTypes::isNumeric(right)) return promote(left, right);
            if (isAnyType(left) || isAnyType(right)) return IrTypes::any();
            return cannotApply();
        case TokenType::MINUS:
        case TokenType::SLASH:
        case TokenType::PERCENT:
            if (IrTypes::isNumeric(left) && IrTypes::isNumeric(right)) return promote(left, right);
            if (isAnyType(left) || isAnyType(right)) return IrTypes::any();
            return cannotApply();
        case TokenType::EQUAL_EQUAL:
        case TokenType::BANG_EQUAL: {
            // Equality is allowed between identical types, against null (which
            // resolves to Any), or between a nullable type and its inner type.
            // An erased generic (e.g. `V?` from `map.get(k)`) is `Any` or
            // `Any?`; either compares against anything at runtime.
            const IrTypeNullable* leftNullable = irAs<IrTypeNullable>(left);
            const IrTypeNullable* rightNullable = irAs<IrTypeNullable>(right);
            IrType leftBare = leftNullable ? leftNullable->inner : left;
            IrType rightBare = rightNullable ? rightNullable->inner : right;
            bool nullCompare = isAnyType(leftBare) || isAnyType(rightBare) || isNullType(left) || isNullType(right);
            bool nullableMatch = (leftNullable && irEquals(leftNullable->inner, right)) || (rightNullable && irEquals(rightNullable->inner, left));
            // A pack that never said what equal means used to compare anyway,
            // and the backends did not agree on what that meant: the
            // interpreter compared structurally and LLVM compared addresses, so
            // the same program answered differently under `az run` and `az
            // build`. It is an error now, and the message says how to fix it.
            // Everything else the branch accepts is unaffected.
            const IrTypeNamed* bareNamed = irAs<IrTypeNamed>(leftBare);
            bool same = irEquals(left, right);
            // A tuple or an array compares part by part, each part by its own
            // `==`: a part that has none makes the whole incomparable.
            if ((same || nullableMatch) && !nullCompare && !bareNamed) {
                if (std::optional<std::string> part = incomparablePart(leftBare)) {
                    errors.push_back("line " + str(line) + ": cannot compare two '" + shown(leftBare) + "' values - its part '" + *part +
                                     "' does not implement PartialEqual; add 'derive Equal for " + *part + "', or write 'impl PartialEqual for " +
                                     *part + " { oper== &.(rhs: Self&): Bool … }'");
                    return IrType{};
                }
            }
            if (same && bareNamed && !nullCompare && !comparesEqual(bareNamed->name)) {
                const std::string& n = bareNamed->name;
                errors.push_back("line " + str(line) + ": cannot compare two '" + n + "' values - " + n +
                                 " does not implement PartialEqual; add 'derive Equal for " + n +
                                 "' to compare it field by field, or write 'impl PartialEqual for " + n + " { oper== &.(rhs: Self&): Bool … }'");
                return IrType{};
            }
            if (same || nullCompare || nullableMatch) return IrTypes::boolean();
            errors.push_back("line " + str(line) + ": cannot compare " + toString(left) + " and " + toString(right));
            return IrType{};
        }
        case TokenType::LESS:
        case TokenType::LESS_EQUAL:
        case TokenType::GREATER:
        case TokenType::GREATER_EQUAL: {
            // Any (e.g. an erased generic T) compares at runtime. The built-ins
            // std declares `Order` - numbers, `Char`, `Bool` (`false < true`)
            // and `String` (by code point) - compare.
            bool anyInvolved = isAnyType(left) || isAnyType(right);
            bool ordered = IrTypes::isNumeric(left) || irIs<IrTypeChar>(left) || irIs<IrTypeBool>(left) || irIs<IrTypeString>(left);
            if (!anyInvolved && (!irEquals(left, right) || !ordered)) {
                errors.push_back("line " + str(line) + ": cannot compare " + toString(left) + " and " + toString(right) + " with '" + opName + "'");
                return IrType{};
            }
            return IrTypes::boolean();
        }
        // `a <=> b` on a built-in: the integers, `Char`, `Bool` and `String`
        // are totally ordered and answer `Compare`; the floating-point types
        // are not - a NaN relates to nothing - and answer `PartialCompare`.
        // Which one comes back is the whole totality claim, so it is decided
        // here rather than left to the operand types to agree on.
        case TokenType::SPACESHIP: {
            bool comparable = irEquals(left, right) &&
                              (IrTypes::isNumeric(left) || irIs<IrTypeChar>(left) || irIs<IrTypeBool>(left) || irIs<IrTypeString>(left));
            if (isAnyType(left) || isAnyType(right)) return make(arena, IrTypeNamed{"PartialCompare"});
            if (!comparable) {
                errors.push_back("line " + str(line) + ": cannot compare " + toString(left) + " and " + toString(right) + " with '<=>'");
                return IrType{};
            }
            if (IrTypes::isFloat(left)) return make(arena, IrTypeNamed{"PartialCompare"});
            return make(arena, IrTypeNamed{"Compare"});
        }
        case TokenType::AND_AND:
        case TokenType::OR_OR:
            if (!irIs<IrTypeBool>(left) || !irIs<IrTypeBool>(right)) {
                errors.push_back("line " + str(line) + ": '" + opName + "' requires Bool operands, got " + toString(left) + " and " + toString(right));
                return IrType{};
            }
            return IrTypes::boolean();
        case TokenType::AMP:
        case TokenType::PIPE:
        case TokenType::CARET:
        case TokenType::SHIFT_LEFT:
        case TokenType::SHIFT_RIGHT:
        case TokenType::SHIFT_RIGHT_UNSIGNED:
            if (isAnyType(left) || (isAnyType(right) && !isShift(op))) return IrTypes::any();
            if (!IrTypes::isInteger(left) || !IrTypes::isInteger(right)) {
                errors.push_back("line " + str(line) + ": '" + opName + "' requires integer operands, got " + toString(left) + " and " + toString(right));
                return IrType{};
            }
            if (isShift(op) && irCast<IrTypeInteger>(right).bits > 64 && irCast<IrTypeInteger>(left).bits <= 64) {
                errors.push_back("line " + str(line) + ": " + toString(left) + " is shifted by a count of at most 64 bits, got " + toString(right));
                return IrType{};
            }
            return left;
        default:
            errors.push_back("line " + str(line) + ": unknown binary op " + opName);
            return IrType{};
    }
}

}  // namespace azora
