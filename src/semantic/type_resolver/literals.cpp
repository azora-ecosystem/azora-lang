// TypeResolver: : sequence and
// associative literals (storage or a bracket constructor), `where` clauses at
// calls, members and constructions, bounds passed on by generic code, the
// declared types erased values carry, spread sizes, and adoptLiteralType.
#include "semantic/type_resolver.h"

#include "base/collections.h"
#include "base/numbers.h"
#include "base/text.h"
#include "frontend/ast_util.h"
#include "ir/mangling.h"
#include "semantic/member_types.h"
#include "semantic/program_passes.h"

#include <algorithm>
#include <limits>

namespace azora {

namespace {

const char* const STANDARD_MAP = "LinkedHashMap";

bool isAnyType(const IrType& type) { return irIs<IrTypeAny>(type); }

Expr ungrouped(Expr value) {
    while (const ExprGrouping* grouping = as<ExprGrouping>(value)) value = grouping->expr;
    return value;
}

}  // namespace

IrType TypeResolver::resolveArrayLiteral(ExprArrayLiteral& expr) {
    // Where there may be nothing, the elements are of what there is otherwise.
    if (const TypeRefNullable* optional = as<TypeRefNullable>(expr.contextualType)) expr.contextualType = optional->inner;
    IrType expected = expr.contextualType ? tryResolveType(expr.contextualType, expr.line) : IrType{};
    const IrTypeArray* target = irAs<IrTypeArray>(expected);
    if (expected && !isAnyType(expected) && !isUnboundTypeParam(expected) && !target) return resolveFactoryLiteral(expr, expected);
    // An element type nobody has bound - a type parameter, erased to `Any` -
    // says nothing about the elements, so they say what it is.
    IrType element;
    if (target && !isAnyType(target->element) && !isUnboundTypeParam(target->element)) element = target->element;
    if (!element && expr.elements.empty() && target) return expected;
    if (!element && expr.elements.empty()) {
        errors.push_back("line " + str(expr.line) + ": cannot infer element type of empty sequence literal; provide Array<T> or another collection context");
        return IrType{};
    }
    std::vector<IrType> given;
    for (const Expr& value : expr.elements) {
        if (element) seedExpectedValue(value, element);
        IrType own = resolveExpr(value);
        if (!own) return IrType{};
        given.push_back(own);
        if (!element) {
            // Inner literal lengths describe values, not distinct element types.
            if (const IrTypeArray* array = irAs<IrTypeArray>(own)) {
                element = make(arena, IrTypeArray{array->element, std::nullopt, array->lent});
            } else {
                element = own;
            }
        }
        IrType adopted = adoptLiteralType(value, own, element);
        if (!literalElementCompatible(element, adopted)) {
            errors.push_back("line " + str(lineOf(value)) + ": collection element must have type " + shown(element) + ", got " + shown(own));
            return IrType{};
        }
        const IrTypeInteger* integer = irAs<IrTypeInteger>(element);
        std::optional<int64_t> literal = untypedIntLiteral(value);
        if (integer && literal && !integerLiteralFits(*literal, *integer)) {
            errors.push_back("line " + str(lineOf(value)) + ": collection element " + str(*literal) + " does not fit " + toString(element));
            return IrType{};
        }
    }
    std::optional<RefKind> lent = target ? target->lent : std::nullopt;
    if (!lent) lent = judgeElements(expr, element, given, !expected);
    IrType resolved = make(arena, IrTypeArray{element, (int64_t)expr.elements.size(), lent});
    expr.contextualType = typeRefOf(arena, resolved);
    return resolved;
}

std::optional<RefKind> TypeResolver::judgeElements(const ExprArrayLiteral& expr, const IrType& element, const std::vector<IrType>& given, bool free) {
    const IrTypeNullable* optional = irAs<IrTypeNullable>(element);
    const IrType& held = optional ? optional->inner : element;
    const IrTypeNamed* named = irAs<IrTypeNamed>(held);
    bool view = named && table.lookupSpec(named->name);
    // Tuples are judged where the array is kept.
    if (!irIs<IrTypeArray>(held) && !view && !(named && (table.lookupStruct(named->name) || table.lookupSlot(named->name)))) return std::nullopt;
    std::optional<RefKind> shown;
    Expr owned;
    for (const Expr& e : expr.elements) {
        const ExprIsolated* written = copiedByValue(element) ? nullptr : as<ExprIsolated>(ungrouped(e));
        if (!written || !isBorrow(written->op)) {
            owned = e;
        } else if (shown != RefKind::BORROWED) {
            shown = written->op == OwnershipOp::BORROW ? RefKind::MUTABLE : RefKind::BORROWED;
        }
    }
    if (shown && owned) {
        errors.push_back("line " + str(lineOf(owned)) + ": an array owns every element or shows every one where it is; borrow this one too, or give the others with 'take' or '.clone()'");
    }
    if (shown) return shown;
    for (size_t i = 0; i < expr.elements.size(); i++) {
        const Expr& e = expr.elements[i];
        size_t before = errors.size();
        // What is given to a spec is a pack, or another view of one.
        checkHeldByLiteral(e, view ? given[i] : element);
        if (errors.size() == before) continue;
        // A literal is resolved again once more is known of it, and says this once.
        bool known = std::any_of(errors.begin(), errors.end() - 1, [&](const std::string& said) { return startsWith(said, errors.back()); });
        std::optional<std::string> place = free ? ownedPlaceSpelling(ungrouped(e)) : std::nullopt;
        if (known) errors.pop_back();
        else if (place) errors.back() += ", or show every element where it is, as with '" + *place + ".&'";
    }
    return std::nullopt;
}

bool TypeResolver::integerLiteralFits(int64_t value, const IrTypeInteger& type) {
    if (type.bits >= 64) return type.isSigned || value >= 0;
    if (type.isSigned) {
        int64_t bound = (int64_t)1 << (type.bits - 1);
        return value >= -bound && value < bound;
    }
    return value >= 0 && value < ((int64_t)1 << type.bits);
}

IrType TypeResolver::resolveFactoryLiteral(ExprArrayLiteral& expr, const IrType& target) {
    const IrTypeNamed* named = irAs<IrTypeNamed>(target);
    const FunctionSymbol* factory = named ? table.lookupTypeStatic(named->name, BRACKET_CONSTRUCTOR) : nullptr;
    if (!named || !factory) {
        errors.push_back("line " + str(expr.line) + ": type '" + toString(target) +
                         "' has no variadic constructor for a '[…]' literal; declare 'ctor .(...elements: T)' in its impl (a spec: 'ctor "
                         ".(...elements: T): Self { … }') or construct it explicitly");
        return IrType{};
    }
    if (!factoryConstraintHolds(*named, *factory, expr.line)) return IrType{};
    auto [element, built] = literalFactoryTypes(arena, table, *named, *factory);
    if (!isCompatible(target, built)) {
        errors.push_back("line " + str(expr.line) + ": the variadic constructor of '" + toString(target) + "' builds " + toString(built) + ", not " +
                         toString(target));
        return IrType{};
    }
    for (const Expr& value : expr.elements) {
        seedExpectedValue(value, element);
        IrType own = resolveExpr(value);
        if (!own) return IrType{};
        if (!isCompatible(element, adoptLiteralType(value, own, element))) {
            errors.push_back("line " + str(lineOf(value)) + ": an element of a '" + toString(target) + "' literal must have type " + shown(element) +
                             ", got " + shown(own));
            return IrType{};
        }
        checkHeldByLiteral(value, own);
    }
    expr.literalFactory = factory->name;
    return target;
}

void TypeResolver::checkHeldByLiteral(const Expr& element, const IrType& type) {
    // A generic function never destroys a value of its own type parameter, so the collection is its one owner.
    if (placeTypeParam(element)) return;
    const ExprIsolated* written = as<ExprIsolated>(ungrouped(element));
    if (written && isBorrow(written->op) && !copiedByValue(type)) {
        std::string place = borrowSpelling(written->value);
        errors.push_back("line " + str(lineOf(element)) + ": cannot store a borrow of '" + place + "' in a collection, which owns its elements; transfer ownership with 'take " +
                         place + "', or create an independent value with '" + place + ".clone()'");
        return;
    }
    checkByValueTransfer(element, type, lineOf(element), true);
}

IrType TypeResolver::standardMapTarget(const IrType& key, const IrType& value) {
    std::optional<std::string> name;
    for (const std::string& candidate : table.allStructNames()) {
        if (candidate == STANDARD_MAP || endsWith(candidate, std::string("__") + STANDARD_MAP)) {
            name = candidate;
            break;
        }
    }
    if (!name) return IrType{};
    const FunctionSymbol* factory = table.lookupTypeStatic(*name, BRACKET_CONSTRUCTOR);
    if (!factory || !takesEntries(*factory)) return IrType{};
    return make(arena, IrTypeNamed{*name, {key, value}});
}

bool TypeResolver::takesEntries(const FunctionSymbol& factory) {
    if (factory.paramTypeRefs.empty()) return false;
    TypeRef declared = factory.paramTypeRefs.front();
    if (const TypeRefArray* array = as<TypeRefArray>(declared)) declared = array->element;
    const TypeRefTuple* tuple = as<TypeRefTuple>(declared);
    return tuple && tuple->elements.size() == 2;
}

IrType TypeResolver::resolveEntriesFactoryLiteral(ExprMapLit& expr, const IrType& target) {
    const IrTypeNamed* named = irAs<IrTypeNamed>(target);
    const FunctionSymbol* factory = named ? table.lookupTypeStatic(named->name, BRACKET_CONSTRUCTOR) : nullptr;
    if (factory && !takesEntries(*factory)) factory = nullptr;
    if (!named || !factory) {
        errors.push_back("line " + str(expr.line) + ": type '" + toString(target) +
                         "' has no variadic constructor for a '[k: v]' literal; declare 'ctor .(...entries: (K, V))' in its impl (a spec: 'ctor "
                         ".(...entries: (K, V)): Self { … }') or construct it explicitly");
        return IrType{};
    }
    if (!factoryConstraintHolds(*named, *factory, expr.line)) return IrType{};
    auto [entry, built] = literalFactoryTypes(arena, table, *named, *factory);
    const IrTypeTuple& entryTuple = irCast<IrTypeTuple>(entry);
    IrType keyType = azora::at(entryTuple.elements, 0);
    IrType valueType = azora::at(entryTuple.elements, 1);
    if (!isCompatible(target, built)) {
        errors.push_back("line " + str(expr.line) + ": the variadic constructor of '" + toString(target) + "' builds " + toString(built) + ", not " +
                         toString(target));
        return IrType{};
    }
    for (const auto& [key, value] : expr.entries) {
        seedExpectedValue(key, keyType);
        IrType ownKey = resolveExpr(key);
        if (!ownKey) return IrType{};
        if (!isCompatible(keyType, adoptLiteralType(key, ownKey, keyType))) {
            errors.push_back("line " + str(lineOf(key)) + ": a key of a '" + toString(target) + "' literal must have type " + shown(keyType) +
                             ", got " + shown(ownKey));
            return IrType{};
        }
        checkHeldByLiteral(key, ownKey);
        seedExpectedValue(value, valueType);
        IrType ownValue = resolveExpr(value);
        if (!ownValue) return IrType{};
        if (!isCompatible(valueType, adoptLiteralType(value, ownValue, valueType))) {
            errors.push_back("line " + str(lineOf(value)) + ": a value of a '" + toString(target) + "' literal must have type " + shown(valueType) +
                             ", got " + shown(ownValue));
            return IrType{};
        }
        checkHeldByLiteral(value, ownValue);
    }
    expr.literalFactory = factory->name;
    return target;
}

void TypeResolver::checkCallConstraints(const ExprCall& expr, const FunctionSymbol& func, const Bindings& bindings,
                                        const std::optional<std::string>& variadicParam, const std::vector<IrType>& argTypes,
                                        const OrderedMap<int32_t, std::optional<int64_t>>& spreadSizes) {
    const Expr& clause = func.whereClause;
    if (!clause) return;
    ConstraintEvaluator::Bindings decided;
    for (const std::string& param : func.typeParams) {
        if (param == variadicParam) {
            std::optional<int64_t> size = 0;
            std::vector<std::shared_ptr<ConstraintEvaluator::Binding>> elements;
            for (int64_t index = std::max<int64_t>((int64_t)func.params.size() - 1, 0); index < (int64_t)argTypes.size(); index++) {
                const std::optional<int64_t>* spread = spreadSizes.get((int32_t)index);
                std::optional<int64_t> count = spread ? *spread : std::optional<int64_t>(1);
                if (!size || !count || *count < 0 || *size > std::numeric_limits<int64_t>::max() - *count) {
                    size = std::nullopt;
                } else {
                    size = *size + *count;
                }
                if (count && *count == 0) continue;
                // A runtime spread might be empty: its nonconforming type alone
                // cannot disprove the universal element-wise bound.
                std::optional<ConstraintEvaluator::Binding> element =
                    count ? concreteConstraintBinding(typeRefOf(arena, argTypes[(size_t)index])) : std::nullopt;
                elements.push_back(element ? std::make_shared<ConstraintEvaluator::Binding>(*element) : nullptr);
            }
            ConstraintEvaluator::Binding pack;
            pack.kind = ConstraintEvaluator::Binding::Kind::Pack;
            pack.length = size;
            pack.elementTypes = std::move(elements);
            decided.set(param, std::move(pack));
            continue;
        }
        const std::vector<TypeRef>* bound = bindings.get(param);
        if (!bound || bound->size() != 1) continue;
        std::optional<ConstraintEvaluator::Binding> binding = concreteConstraintBinding(bound->front());
        if (!binding) continue;
        decided.set(param, *binding);
    }
    ConstraintEvaluator::Outcome outcome = ConstraintEvaluator::evaluate(arena, clause, decided, &table);
    if (outcome.kind == ConstraintEvaluator::Outcome::Kind::Violated) {
        errors.push_back("line " + str(expr.line) + ": '" + expr.callee + "' does not satisfy its 'where' clause here: " + outcome.text);
    }
}

void TypeResolver::checkMemberConstraints(const std::string& name, const std::vector<std::string>& typeParams, const Expr& whereClause,
                                          const Bindings& bindings, int32_t line) {
    if (!whereClause) return;
    ConstraintEvaluator::Bindings decided;
    for (const std::string& param : typeParams) {
        const std::vector<TypeRef>* bound = bindings.get(param);
        if (!bound || bound->size() != 1) continue;
        std::optional<ConstraintEvaluator::Binding> binding = concreteConstraintBinding(bound->front());
        if (!binding) continue;
        decided.set(param, *binding);
    }
    ConstraintEvaluator::Outcome outcome = ConstraintEvaluator::evaluate(arena, whereClause, decided, &table);
    if (outcome.kind == ConstraintEvaluator::Outcome::Kind::Violated) {
        errors.push_back("line " + str(line) + ": '" + name + "' does not satisfy its 'where' clause here: " + outcome.text);
    }
}

void TypeResolver::checkPassedOn(const std::string& callee, const std::vector<std::string>& typeParams, const Expr& clause,
                                 const std::vector<PassedArgument>& arguments, const OrderedSet<std::string>& decided, int32_t line, bool writable) {
    if (!clause || typeParams.empty()) return;
    // What each of the callee's parameters is here, where a declaration tells:
    // `Conv<T>` asked of it reads `T` as the caller's type.
    OrderedMap<std::string, TypeRef> passedRefs;
    for (const std::string& param : typeParams) {
        TypeRef found;
        for (const PassedArgument& passed : arguments) {
            TypeRef declared = declaredRefOf(passed.argument);
            if (!declared) continue;
            found = bindRef(passed.parameter, declared, param);
            if (found) break;
        }
        if (!found) continue;
        if (TypeRef ref = unborrowed(found)) passedRefs.set(param, ref);
    }
    for (const std::string& param : typeParams) {
        if (decided.contains(param)) continue;
        Bounds::BoundSet required = Bounds::required(clause, param);
        if (required.items.empty()) continue;
        const TypeRef* passed = passedRefs.get(param);
        TypeRef ref = passed ? *passed : TypeRef{};
        const TypeRefNamed* bare = as<TypeRefNamed>(unborrowed(ref));
        if (bare && !(bare->args.empty() && currentFuncTypeParams.contains(bare->name))) bare = nullptr;
        if (bare) {
            const Bounds::BoundSet* has = currentTypeParamBounds.get(bare->name);
            static const std::vector<Bounds::Bound> none;
            const std::vector<Bounds::Bound>& hasItems = has ? has->items : none;
            OrderedSet<std::string> unknown;
            for (const std::string& p : typeParams) {
                if (!passedRefs.contains(p)) unknown.add(p);
            }
            for (const Bounds::Bound& bound : required.items) {
                // A bound whose arguments name a parameter nothing here tells
                // is asked of its spec alone.
                Bounds::Bound spec = Bounds::withDefaults(arena, Bounds::substituted(arena, bound, passedRefs), std::optional<std::string>(bare->name), &table);
                if (std::any_of(spec.args.begin(), spec.args.end(), [&](const TypeRef& arg) { return mentionsAny(arg, unknown); })) {
                    spec = Bounds::Bound{spec.spec, {}};
                }
                if (Bounds::includes(arena, hasItems, spec, &table)) continue;
                std::string shownSpec = Bounds::shown(spec);
                errors.push_back("line " + str(line) + ": '" + param + "' of '" + callee + "' must be " + shownSpec + ", and '" + bare->name +
                                 "' is not declared to be; add 'where " + bare->name + ": " + shownSpec + "'");
            }
        } else if (ref) {
            std::optional<ConstraintEvaluator::Binding> binding = ConstraintEvaluator::bindingOf(arena, ref);
            if (!binding) continue;
            ConstraintEvaluator::Bindings one;
            one.set(param, *binding);
            ConstraintEvaluator::Outcome outcome = ConstraintEvaluator::evaluate(arena, clause, one, &table, assumedTypeParams());
            if (outcome.kind == ConstraintEvaluator::Outcome::Kind::Violated) {
                errors.push_back("line " + str(line) + ": '" + callee + "' does not satisfy its 'where' clause here: " + outcome.text);
            }
        } else if (std::all_of(required.items.begin(), required.items.end(), [&](const Bounds::Bound& b) { return isWitnessSpec(b.spec); })) {
            // left to lowering
        } else if (std::any_of(arguments.begin(), arguments.end(),
                               [&](const PassedArgument& a) { return isErased(a.type) && bindsBare(a.parameter, param); })) {
            std::vector<std::string> shownBounds;
            for (const Bounds::Bound& b : required.items) shownBounds.push_back(Bounds::shown(b));
            errors.push_back("line " + str(line) + ": cannot tell which type '" + param + "' of '" + callee + "' is here, so its bound '" + param + ": " +
                             join(shownBounds, ", ") + "' cannot be checked; " +
                             (writable ? "write it, as in '" + callee + "<…>(…)'" : std::string("give the argument a declared type, as in 'fin value: Type = …'")));
        }
    }
}

bool TypeResolver::mentionsAny(const TypeRef& ref, const OrderedSet<std::string>& names) {
    auto any = [&](const std::vector<TypeRef>& refs) {
        return std::any_of(refs.begin(), refs.end(), [&](const TypeRef& r) { return mentionsAny(r, names); });
    };
    switch (ref.kind()) {
        case TypeRefKind::Named: {
            const TypeRefNamed& named = cast<TypeRefNamed>(ref);
            return (named.args.empty() && names.contains(named.name)) || any(named.args);
        }
        case TypeRefKind::Reference: return mentionsAny(cast<TypeRefReference>(ref).inner, names);
        case TypeRefKind::Nullable: return mentionsAny(cast<TypeRefNullable>(ref).inner, names);
        case TypeRefKind::Pointer: return mentionsAny(cast<TypeRefPointer>(ref).inner, names);
        case TypeRefKind::Array: return mentionsAny(cast<TypeRefArray>(ref).element, names);
        case TypeRefKind::Tuple: return any(cast<TypeRefTuple>(ref).elements);
        case TypeRefKind::Function: return any(cast<TypeRefFunction>(ref).params) || mentionsAny(cast<TypeRefFunction>(ref).ret, names);
        default: return false;
    }
}

bool TypeResolver::isWitnessSpec(const std::string& spec) {
    std::string shownSpec = Bounds::shown(spec);
    for (const char* witness : {Witnesses::HASH, Witnesses::EQUAL, Witnesses::ORDER, Witnesses::CLONE, Witnesses::PARTIAL_ORDER, Witnesses::DISPLAY,
                                Witnesses::STEP}) {
        if (shownSpec == witness) return true;
    }
    return false;
}

bool TypeResolver::isErased(const IrType& type) {
    if (irIs<IrTypeAny>(type)) return true;
    const IrTypeNullable* nullable = irAs<IrTypeNullable>(type);
    return nullable && irIs<IrTypeAny>(nullable->inner);
}

bool TypeResolver::bindsBare(const TypeRef& pattern, const std::string& param) {
    TypeRef bare = unborrowed(pattern);
    if (const TypeRefNamed* named = as<TypeRefNamed>(bare)) return named->args.empty() && named->name == param;
    if (const TypeRefNullable* nullable = as<TypeRefNullable>(bare)) return bindsBare(nullable->inner, param);
    return false;
}

TypeRef TypeResolver::unborrowed(const TypeRef& ref) {
    if (const TypeRefReference* reference = as<TypeRefReference>(ref)) return unborrowed(reference->inner);
    return ref;
}

TypeRef TypeResolver::declaredRefOf(const Expr& expr) {
    switch (expr.kind()) {
        case ExprKind::Identifier: {
            const VariableSymbol* variable = table.lookupVariable(cast<ExprIdentifier>(expr).name);
            return variable ? variable->declaredRef : TypeRef{};
        }
        case ExprKind::Grouping: return declaredRefOf(cast<ExprGrouping>(expr).expr);
        // `take x`, `lend x`, `x.&`: still `x`'s value, of `x`'s type.
        case ExprKind::Isolated: return declaredRefOf(cast<ExprIsolated>(expr).value);
        case ExprKind::Member: {
            const ExprMember& member = cast<ExprMember>(expr);
            return fieldRefOf(member.target, member.name);
        }
        // `xs[i]` where `xs: Array<U>` holds a `U`; through any other type, what its
        // `oper[]` declares it answers (`T&|self|` of a `List<T>`).
        case ExprKind::Index: {
            const ExprIndex& index = cast<ExprIndex>(expr);
            TypeRef array = unborrowed(declaredRefOf(index.target));
            if (const TypeRefArray* a = as<TypeRefArray>(array)) return a->element;
            if (const TypeRefNamed* named = as<TypeRefNamed>(array)) {
                if (!named->args.empty() && named->name == Intrinsics::ARRAY) return named->args.front();
                return memberReturnRef(index.target, "oper[]", {index.index});
            }
            return TypeRef{};
        }
        case ExprKind::MethodCall: {
            const ExprMethodCall& call = cast<ExprMethodCall>(expr);
            if (call.name == "clone" && call.args.empty()) return declaredRefOf(call.target);
            return memberReturnRef(call.target, call.name, call.args);
        }
        case ExprKind::Call: {
            const ExprCall& call = cast<ExprCall>(expr);
            if (TypeRef returned = returnedRefOf(call)) return returned;
            // `f(x)` through a value declared `(U&) -> U`.
            const VariableSymbol* variable = table.lookupVariable(call.callee);
            const TypeRefFunction* function = variable ? as<TypeRefFunction>(unborrowed(variable->declaredRef)) : nullptr;
            return function ? function->ret : TypeRef{};
        }
        // Both branches declared alike: the expression is of that type.
        case ExprKind::IfExpr: {
            const ExprIfExpr& branch = cast<ExprIfExpr>(expr);
            TypeRef then = declaredRefOf(branch.thenExpr);
            if (!then) return TypeRef{};
            TypeRef otherwise = declaredRefOf(branch.elseExpr);
            return otherwise && sameTypeRef(then, otherwise) ? then : TypeRef{};
        }
        // `pair.0` where `pair: (U, Int)`.
        case ExprKind::TupleAccess: {
            const ExprTupleAccess& access = cast<ExprTupleAccess>(expr);
            const TypeRefTuple* tuple = as<TypeRefTuple>(unborrowed(declaredRefOf(access.target)));
            if (!tuple || access.index < 0 || (size_t)access.index >= tuple->elements.size()) return TypeRef{};
            return tuple->elements[(size_t)access.index];
        }
        // What a `U^` leads to is a `U`; through any other type, what its `oper.*` declares it answers.
        case ExprKind::Deref: {
            const Expr& target = cast<ExprDeref>(expr).target;
            const TypeRefPointer* pointer = as<TypeRefPointer>(unborrowed(declaredRefOf(target)));
            return pointer ? pointer->inner : memberReturnRef(target, "oper.*", {});
        }
        // `maybe ?? fallback` where `maybe: U?` and `fallback: U`.
        case ExprKind::NullCoalesce: {
            const ExprNullCoalesce& coalesce = cast<ExprNullCoalesce>(expr);
            TypeRef right = declaredRefOf(coalesce.right);
            if (!right) return TypeRef{};
            TypeRef left = unborrowed(declaredRefOf(coalesce.left));
            if (!left) return TypeRef{};
            const TypeRefNullable* nullable = as<TypeRefNullable>(left);
            return sameTypeRef(nullable ? nullable->inner : left, right) ? right : TypeRef{};
        }
        default: return TypeRef{};
    }
}

TypeRef TypeResolver::fieldRefOf(const Expr& target, const std::string& field) {
    TypeRef declared = unborrowed(declaredRefOf(target));
    // `pair.0` reads a tuple's element by position.
    if (const TypeRefTuple* tuple = as<TypeRefTuple>(declared)) {
        std::optional<int32_t> index = toIntOrNull(field, 10);
        if (!index || *index < 0 || (size_t)*index >= tuple->elements.size()) return TypeRef{};
        return tuple->elements[(size_t)*index];
    }
    const TypeRefNamed* owner = as<TypeRefNamed>(declared);
    if (!owner) return TypeRef{};
    const StructType* structType = table.lookupStruct(owner->name);
    // Not a field: a property, read as `list.first`.
    TypeRef ref;
    if (structType) {
        for (const StructField& f : structType->fields) {
            if (f.name == field) {
                ref = f.typeRef;
                break;
            }
        }
    }
    if (!ref) return memberReturnRef(target, field, {});
    if (owner->args.size() != structType->typeParams.size()) return structType->typeParams.empty() ? ref : TypeRef{};
    Bindings bindings;
    for (size_t i = 0; i < structType->typeParams.size(); i++) bindings.set(structType->typeParams[i], {owner->args[i]});
    return substituteTypeParams(ref, bindings);
}

TypeRef TypeResolver::memberReturnRef(const Expr& target, const std::string& name, const std::vector<Expr>& args) {
    const TypeRefNamed* owner = as<TypeRefNamed>(unborrowed(declaredRefOf(target)));
    if (!owner) return TypeRef{};
    // A member signature: returned, ownerParams, memberParams, params.
    TypeRef returned;
    std::vector<std::string> ownerParams;
    std::vector<std::string> memberParams;
    std::vector<TypeRef> params;
    bool found = false;
    std::optional<std::string> mangled = table.lookupMethod(owner->name, name);
    const FunctionSymbol* func = mangled ? table.lookupFunction(*mangled) : nullptr;
    if (func && func->returnTypeRef) {
        returned = func->returnTypeRef;
        if (const StructType* structType = table.lookupStruct(owner->name)) ownerParams = structType->typeParams;
        memberParams = func->typeParams;
        size_t skip = (size_t)std::max(0, 1 + func->contextualParams);
        for (size_t i = skip; i < func->paramTypeRefs.size(); i++) params.push_back(func->paramTypeRefs[i]);
        found = true;
    } else if (const SpecMethodSig* sig = table.lookupSpecMethod(owner->name, name); sig && sig->owner == owner->name && sig->returnTypeRef) {
        returned = sig->returnTypeRef;
        if (const SpecSymbol* spec = table.lookupSpec(owner->name)) ownerParams = spec->typeParams;
        memberParams = sig->typeParams;
        params = sig->paramTypeRefs;
        found = true;
    }
    if (!found) return TypeRef{};
    if (owner->args.size() != ownerParams.size()) return TypeRef{};
    Bindings bindings;
    for (size_t i = 0; i < ownerParams.size(); i++) bindings.set(ownerParams[i], {owner->args[i]});
    TypeRef substituted = substituteTypeParams(returned, bindings);
    const TypeRefNamed* own = as<TypeRefNamed>(unborrowed(substituted));
    if (own && !(own->args.empty() && contains(memberParams, own->name))) own = nullptr;
    if (own) {
        if (std::any_of(args.begin(), args.end(), [](const Expr& a) { return is<ExprNamedArg>(a) || is<ExprSpread>(a); })) return TypeRef{};
        for (size_t i = 0; i < params.size() && i < args.size(); i++) {
            TypeRef declared = declaredRefOf(args[i]);
            if (!declared) continue;
            if (TypeRef bound = bindRef(params[i], declared, own->name)) return bound;
        }
        return TypeRef{};
    }
    return mentionsAny(substituted, memberParams) ? TypeRef{} : substituted;
}

bool TypeResolver::mentionsAny(const TypeRef& ref, const std::vector<std::string>& names) {
    auto any = [&](const std::vector<TypeRef>& refs) {
        return std::any_of(refs.begin(), refs.end(), [&](const TypeRef& r) { return mentionsAny(r, names); });
    };
    switch (ref.kind()) {
        case TypeRefKind::Named: {
            const TypeRefNamed& named = cast<TypeRefNamed>(ref);
            return (named.args.empty() && contains(names, named.name)) || any(named.args);
        }
        case TypeRefKind::Reference: return mentionsAny(cast<TypeRefReference>(ref).inner, names);
        case TypeRefKind::Nullable: return mentionsAny(cast<TypeRefNullable>(ref).inner, names);
        case TypeRefKind::Pointer: return mentionsAny(cast<TypeRefPointer>(ref).inner, names);
        case TypeRefKind::Array: return mentionsAny(cast<TypeRefArray>(ref).element, names);
        case TypeRefKind::Tuple: return any(cast<TypeRefTuple>(ref).elements);
        case TypeRefKind::Failable: return mentionsAny(cast<TypeRefFailable>(ref).ok, names);
        case TypeRefKind::Function: return any(cast<TypeRefFunction>(ref).params) || mentionsAny(cast<TypeRefFunction>(ref).ret, names);
        default: return false;
    }
}

TypeRef TypeResolver::returnedRefOf(const ExprCall& call) {
    if (call.receiver) return TypeRef{};
    const FunctionSymbol* func = table.lookupFunction(call.callee);
    if (!func) return TypeRef{};
    const TypeRefNamed* returned = as<TypeRefNamed>(unborrowed(func->returnTypeRef));
    if (!returned) return TypeRef{};
    auto at = std::find(func->typeParams.begin(), func->typeParams.end(), returned->name);
    if (!returned->args.empty() || at == func->typeParams.end()) return TypeRef{};
    size_t index = (size_t)(at - func->typeParams.begin());
    if (index < call.typeArgs.size() && !isHole(call.typeArgs[index])) return call.typeArgs[index];
    if (std::any_of(call.args.begin(), call.args.end(), [](const Expr& a) { return is<ExprNamedArg>(a) || is<ExprSpread>(a); })) return TypeRef{};
    for (size_t i = 0; i < func->paramTypeRefs.size() && i < call.args.size(); i++) {
        TypeRef declared = declaredRefOf(call.args[i]);
        if (!declared) continue;
        if (TypeRef bound = bindRef(func->paramTypeRefs[i], declared, returned->name)) return bound;
    }
    return TypeRef{};
}

TypeRef TypeResolver::bindRef(const TypeRef& pattern, const TypeRef& actual, const std::string& param) {
    TypeRef p = unborrowed(pattern);
    if (!p) return TypeRef{};
    TypeRef a = unborrowed(actual);
    if (!a) return TypeRef{};
    switch (p.kind()) {
        case TypeRefKind::Named: {
            const TypeRefNamed& named = cast<TypeRefNamed>(p);
            if (named.args.empty() && named.name == param) return a;
            const TypeRefArray* actualArray = as<TypeRefArray>(a);
            if (named.name == Intrinsics::ARRAY && actualArray && !named.args.empty()) return bindRef(named.args[0], actualArray->element, param);
            const TypeRefNamed* actualNamed = as<TypeRefNamed>(a);
            if (actualNamed && sameTypeName(named.name, actualNamed->name) && actualNamed->args.size() == named.args.size()) {
                for (size_t i = 0; i < named.args.size(); i++) {
                    if (TypeRef bound = bindRef(named.args[i], actualNamed->args[i], param)) return bound;
                }
            }
            return TypeRef{};
        }
        case TypeRefKind::Nullable: {
            const TypeRefNullable* nullable = as<TypeRefNullable>(a);
            return bindRef(cast<TypeRefNullable>(p).inner, nullable ? nullable->inner : a, param);
        }
        case TypeRefKind::Array: {
            const TypeRef& element = cast<TypeRefArray>(p).element;
            if (const TypeRefArray* array = as<TypeRefArray>(a)) return bindRef(element, array->element, param);
            if (const TypeRefNamed* named = as<TypeRefNamed>(a)) {
                if (!named->args.empty() && named->name == Intrinsics::ARRAY) return bindRef(element, named->args.front(), param);
            }
            return TypeRef{};
        }
        case TypeRefKind::Tuple: {
            const TypeRefTuple& tuple = cast<TypeRefTuple>(p);
            const TypeRefTuple* actualTuple = as<TypeRefTuple>(a);
            if (!actualTuple || actualTuple->elements.size() != tuple.elements.size()) return TypeRef{};
            for (size_t i = 0; i < tuple.elements.size(); i++) {
                if (TypeRef bound = bindRef(tuple.elements[i], actualTuple->elements[i], param)) return bound;
            }
            return TypeRef{};
        }
        default: return TypeRef{};
    }
}

const IrTypeArray* TypeResolver::resolveSpreadArray(const ExprSpread& expr) {
    IrType source = resolveExpr(expr.array);
    if (!source) return nullptr;
    if (const IrTypeArray* array = irAs<IrTypeArray>(source)) return array;
    errors.push_back("line " + str(expr.line) + ": spread requires an array, got " + toString(source));
    return nullptr;
}

std::optional<int64_t> TypeResolver::knownSpreadSize(const Expr& source, const IrTypeArray& type) {
    switch (source.kind()) {
        case ExprKind::Grouping: return knownSpreadSize(cast<ExprGrouping>(source).expr, type);
        case ExprKind::Identifier: {
            const VariableSymbol* variable = table.lookupVariable(cast<ExprIdentifier>(source).name);
            if (!variable) return std::nullopt;
            for (const auto& [symbol, size] : stableArraySizes) {
                if (symbol == variable) return size;
            }
            return std::nullopt;
        }
        case ExprKind::ArrayLiteral: return (int64_t)cast<ExprArrayLiteral>(source).elements.size();
        case ExprKind::Call: {
            // A signature alone is not proof: a resized array can retain N in
            // Array<T, N>. Qualify a fresh literal result without earlier
            // control flow; more complex producers remain undecided.
            const FuncDecl* decl = declaredFunction(cast<ExprCall>(source).callee);
            if (!decl || decl->body.empty()) return std::nullopt;
            const StmtReturn* ret = as<StmtReturn>(decl->body.back());
            const ExprArrayLiteral* literal = ret ? as<ExprArrayLiteral>(ret->value) : nullptr;
            if (!literal) return std::nullopt;
            for (size_t i = 0; i + 1 < decl->body.size(); i++) {
                if (!is<StmtExprStmt>(decl->body[i])) return std::nullopt;
            }
            return (int64_t)literal->elements.size();
        }
        default: return std::nullopt;  // Mutable fields, casts and other aliases need cardinality tracking.
    }
}

void TypeResolver::rememberArraySize(const VariableSymbol& variable, const Expr& initializer, const IrType& type) {
    if (variable.mutable_ || variable.valueMutable || variable.hasStorageEffects) return;
    if (std::optional<int64_t> size = knownSpreadSize(initializer, irCast<IrTypeArray>(type))) stableArraySizes.emplace_back(&variable, *size);
}

std::optional<ConstraintEvaluator::Binding> TypeResolver::concreteConstraintBinding(const TypeRef& ref) {
    const TypeRefNamed* named = as<TypeRefNamed>(ref);
    if (named && (named->name == "Any" || currentFuncTypeParams.contains(named->name))) return std::nullopt;
    return ConstraintEvaluator::bindingOf(arena, ref);
}

bool TypeResolver::factoryConstraintHolds(const IrTypeNamed& target, const FunctionSymbol& factory, int32_t line) {
    const Expr& clause = factory.whereClause;
    if (!clause) return true;
    ConstraintEvaluator::Bindings bindings;
    for (size_t index = 0; index < factory.typeParams.size(); index++) {
        std::optional<ConstraintEvaluator::Binding> binding;
        if (index < target.constArgs.size() && target.constArgs[index]) {
            binding = ConstraintEvaluator::Binding::constant(*target.constArgs[index]);
        } else if (index < target.args.size() && !isAnyType(target.args[index])) {
            binding = ConstraintEvaluator::bindingOf(arena, typeRefOf(arena, target.args[index]));
        }
        if (!binding) return true;
        bindings.set(factory.typeParams[index], *binding);
    }
    ConstraintEvaluator::Outcome outcome = ConstraintEvaluator::evaluate(arena, clause, bindings, &table);
    if (outcome.kind == ConstraintEvaluator::Outcome::Kind::Violated) {
        errors.push_back("line " + str(line) + ": a '" + toString(IrType(const_cast<IrTypeNamed*>(&target))) +
                         "' literal does not satisfy its constructor's 'where' clause: " + outcome.text);
        return false;
    }
    return true;
}

bool TypeResolver::constructorConstraintHolds(const IrTypeNamed& owner, const Expr& clause, int32_t line) {
    const StructType* structType = table.lookupStruct(owner.name);
    if (!structType) return true;
    ConstraintEvaluator::Bindings bindings;
    for (size_t index = 0; index < structType->typeParams.size(); index++) {
        if (index >= owner.args.size() || isAnyType(owner.args[index])) return true;
        const IrType& argument = owner.args[index];
        // Still generic in the enclosing code's own parameters: its bounds answer.
        const IrTypeNamed* named = irAs<IrTypeNamed>(argument);
        if (named && currentFuncTypeParams.contains(named->name)) return true;
        std::optional<ConstraintEvaluator::Binding> binding = ConstraintEvaluator::bindingOf(arena, typeRefOf(arena, argument));
        if (!binding) return true;
        bindings.set(structType->typeParams[index], *binding);
    }
    ConstraintEvaluator::Outcome outcome = ConstraintEvaluator::evaluate(arena, clause, bindings, &table);
    if (outcome.kind == ConstraintEvaluator::Outcome::Kind::Violated) {
        errors.push_back("line " + str(line) + ": '" + shown(IrType(const_cast<IrTypeNamed*>(&owner))) +
                         "' does not satisfy its constructor's 'where' clause: " + outcome.text);
        return false;
    }
    return true;
}

bool TypeResolver::literalElementCompatible(const IrType& expected, const IrType& actual) {
    if (irEquals(expected, actual) || irIs<IrTypeNothing>(actual)) return true;
    // `[.Menu, null]` in an `Array<Layer?>`: an element is one of what the optional holds, or none.
    if (const IrTypeNullable* optional = irAs<IrTypeNullable>(expected)) {
        const IrTypeNullable* given = irAs<IrTypeNullable>(actual);
        return literalElementCompatible(optional->inner, given ? given->inner : actual);
    }
    // `[Hand(3), Pad()]` in an `Array<Source>`: an element is anything with the spec.
    const IrTypeNamed* spec = irAs<IrTypeNamed>(expected);
    if (spec && table.lookupSpec(spec->name)) return isCompatible(expected, actual);
    const IrTypeArray* e = irAs<IrTypeArray>(expected);
    const IrTypeArray* a = irAs<IrTypeArray>(actual);
    return e && a && (!e->size || e->size == a->size) && literalElementCompatible(e->element, a->element);
}

IrType TypeResolver::adoptLiteralType(const Expr& expr, const IrType& own, const IrType& wanted) {
    // `fin x: Long? = 5` reads the literal at the width the optional holds.
    if (const IrTypeNullable* optional = irAs<IrTypeNullable>(wanted); optional && IrTypes::isNumeric(optional->inner)) {
        return adoptLiteralType(expr, own, optional->inner);
    }
    checkIntegerLiteral(expr, wanted);
    // `1.0` is written the same whether it means a `Double` or a `Float`, so an
    // unsuffixed real literal takes the floating-point type asked for. So does
    // arithmetic on such literals, and on whole numbers beside them.
    if (IrTypes::isFloat(own) && IrTypes::isFloat(wanted) && isUntypedReal(expr)) {
        settleWritten(expr, wanted);
        return wanted;
    }
    if (!IrTypes::isInteger(own) || !IrTypes::isNumeric(wanted)) return own;
    // Arithmetic on literals alone takes an integer width the same way. Not a
    // float's: `7 / 2` is integer division, whatever it lands in.
    if (isLiteralArithmetic(expr)) return IrTypes::isInteger(wanted) ? wanted : own;
    if (!isUntypedIntLiteral(expr)) return own;
    // `4` is an `IntLiteral` until something says which width to read it at. A
    // declared type, a parameter, a cast or a named width all say so; where
    // nothing does, it is an `Int`, which is what `add(4, 5)` means by
    // `add<Int, Int>`.
    settleWritten(expr, wanted);
    return wanted;
}

}  // namespace azora
