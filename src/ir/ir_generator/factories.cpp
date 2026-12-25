// IrGenerator: literal factories, buffer pointers, repeated
// constructions, static `is` checks, aggregate members, iterator steps and
// contextual calls.
#include "ir/ir_generator.h"

#include "base/failure.h"
#include "base/text.h"
#include "ir/mangling.h"
#include "semantic/member_types.h"
#include "semantic/variadic_monomorphizer.h"

namespace azora {

/** The factory that runs a declared `ctor` of the given arity. */
std::string IrGenerator::ctorFactoryName(const std::string& typeName, int32_t arity) { return ctorFactorySymbol(typeName, arity); }

/**
 * An associative literal matched to its target's factory: one direct call
 * receiving a `(key, value)` entry per pair, each key evaluated before its value.
 */
IrExpr IrGenerator::lowerEntriesFactoryLiteral(const ExprMapLit& expr, const std::string& factoryName) {
    if (!expr.contextualType) failWith(FailureKind::NullPointer, "");
    const IrTypeNamed& target = irCast<IrTypeNamed>(resolveType(expr.contextualType));
    const FunctionSymbol* factory = table.lookupFunction(factoryName);
    if (!factory) fail("bracket constructor '" + factoryName + "' is not registered");
    if (factory->params.size() != 1) failArgument(factory->params.empty() ? "List is empty." : "List has more than one element.");
    const IrTypeArray& slots = irCast<IrTypeArray>(factory->params[0].second);
    const IrTypeTuple& entryType = irCast<IrTypeTuple>(literalFactoryTypes(arena, table, target, *factory).first);
    const IrType& keyType = entryType.elements.at(0);
    const IrType& valueType = entryType.elements.at(1);
    std::vector<IrExpr> entries;
    for (const auto& [key, value] : expr.entries) {
        IrExpr k = coerceToFloat(lowerExpr(key), keyType);
        IrExpr v = coerceToFloat(lowerExpr(value), valueType);
        entries.push_back(make(arena, IrExprTupleLit{partsAtSlots({k, v}, irCast<IrTypeTuple>(slots.element), IrType(const_cast<IrTypeTuple*>(&entryType))), slots.element}));
    }
    int64_t count = (int64_t)entries.size();
    std::vector<IrExpr> args{make(arena, IrExprArrayLiteral{std::move(entries), make(arena, IrTypeArray{slots.element, count})})};
    for (const IrExpr& d : factoryDescriptorArgs(factoryName, target, expr.line)) args.push_back(d);
    for (const IrExpr& d : factoryDropArgs(factoryName, target)) args.push_back(d);
    return call(factoryName, std::move(args), IrType(const_cast<IrTypeNamed*>(&target)));
}

/** A literal the resolver matched to its target's factory: one direct call. */
IrExpr IrGenerator::lowerFactoryLiteral(const ExprArrayLiteral& expr, const std::string& factoryName) {
    if (!expr.contextualType) failWith(FailureKind::NullPointer, "");
    const IrTypeNamed& target = irCast<IrTypeNamed>(resolveType(expr.contextualType));
    const FunctionSymbol* factory = table.lookupFunction(factoryName);
    if (!factory) fail("bracket constructor '" + factoryName + "' is not registered");
    if (factory->params.size() != 1) failArgument(factory->params.empty() ? "List is empty." : "List has more than one element.");
    const IrTypeArray& slots = irCast<IrTypeArray>(factory->params[0].second);
    IrType element = literalFactoryTypes(arena, table, target, *factory).first;
    std::vector<IrExpr> elements;
    for (const Expr& e : expr.elements) elements.push_back(seenAsBound(coerceToFloat(lowerKept(e), element), slots.element, element));
    int64_t count = (int64_t)elements.size();
    std::vector<IrExpr> args{make(arena, IrExprArrayLiteral{std::move(elements), make(arena, IrTypeArray{slots.element, count})})};
    for (const IrExpr& d : factoryDescriptorArgs(factoryName, target, expr.line)) args.push_back(d);
    for (const IrExpr& d : factoryDropArgs(factoryName, target)) args.push_back(d);
    return call(factoryName, std::move(args), IrType(const_cast<IrTypeNamed*>(&target)));
}

/** The pointer behind `p.*` when what it points at cannot itself be indexed. */
Expr IrGenerator::bufferPointerTarget(const Expr& target) {
    const ExprDeref* deref = as<ExprDeref>(target);
    if (!deref) return Expr{};
    const IrTypePointer* pointer = irAs<IrTypePointer>(typeOf(lowerExpr(deref->target)));
    if (!pointer) return Expr{};
    return isIndexableType(pointer->inner) ? Expr{} : deref->target;
}

/** Whether `x[i]` means something for a value of this type on its own. */
bool IrGenerator::isIndexableType(const IrType& type) {
    switch (type.kind()) {
        case IrTypeKind::Array:
        case IrTypeKind::Map:
        case IrTypeKind::Set:
        case IrTypeKind::Pointer:
        case IrTypeKind::String:
            return true;
        case IrTypeKind::Named: return (bool)table.lookupMethod(irCast<IrTypeNamed>(type).name, "index");
        default: return false;
    }
}

/** What one slot of an allocated repetition holds; see the resolver's twin. */
IrType IrGenerator::repeatedElementType(const Expr& construct) {
    std::optional<std::string> name;
    if (const ExprInferredMember* m = as<ExprInferredMember>(construct)) name = table.lookupInferredMember(*m);
    else if (const ExprCall* c = as<ExprCall>(construct)) name = c->callee;
    if (!name) return IrType{};
    // A type parameter names no type of its own.
    if (IrTypes::isPrimitiveName(*name)) return IrTypes::fromName(*name);
    if (table.lookupStruct(*name)) return named(*name);
    return IrTypes::any();
}

/** `.(args) * count` - `count` values built by the same construction, or none when the left side names no type. */
IrExpr IrGenerator::lowerRepeatedConstruction(const Expr& construct, const Expr& count) {
    // `alloc .(…) * count` - a buffer of `count` slots.
    if (const ExprAlloc* alloc = as<ExprAlloc>(construct)) {
        IrType element = repeatedElementType(alloc->value);
        if (!element) return IrExpr{};
        const ExprInferredMember* member = as<ExprInferredMember>(alloc->value);
        return call("__allocBuffer", {lowerExpr(count)},
                    make(arena, IrTypePointer{element, alloc->mutable_, member ? table.lookupBufferSlots(*member) : IrType{}}));
    }
    const ExprCall* callExpr = nullptr;
    if (const ExprCall* c = as<ExprCall>(construct)) callExpr = c;
    else if (const ExprInferredMember* m = as<ExprInferredMember>(construct)) callExpr = table.inferredConstructionCall(arena, *m);
    if (!callExpr) return IrExpr{};
    const StructType* structType = table.lookupStruct(callExpr->callee);
    if (!structType) return IrExpr{};
    IrExpr loweredCount = lowerExpr(count);
    if (structType->name == "Array") {
        // `var xs: Array<Int> = .() * 4` writes the element on the declaration, not on the call.
        std::vector<TypeRef> written = constructionArgs("Array", callExpr->typeArgs, std::nullopt);
        TypeRef elementRef = written.empty() ? TypeRef{} : written[0];
        // A type parameter's slot is as wide as generic code reads and writes it.
        IrType element = elementRef ? resolveType(elementRef, scopeTypeParams) : IrTypes::any();
        std::vector<IrExpr> args{loweredCount};
        if (IrExpr described = describedElements(elementRef)) args.push_back(described);
        return call(Intrinsics::ARRAY_FILL, std::move(args), make(arena, IrTypeArray{element, std::nullopt}));
    }
    std::vector<IrExpr> args;
    for (const Expr& a : callExpr->args) args.push_back(lowerExpr(a));
    std::string factory = ctorFactorySymbol(callExpr->callee, (int)args.size() + 1, true);
    if (!table.lookupFunction(factory)) return IrExpr{};
    std::vector<IrExpr> all;
    if (IrExpr self = boundedSelf(callExpr->callee, callExpr->typeArgs, callExpr->line)) all.push_back(self);
    all.insert(all.end(), args.begin(), args.end());
    all.push_back(loweredCount);
    return call(factory, std::move(all), named(callExpr->callee));
}

/**
 * The value a bounded pack's ctor factory runs on, built where the type
 * arguments are known; none for a pack without such a bound.
 */
IrExpr IrGenerator::boundedSelf(const std::string& pack, const std::vector<TypeRef>& typeArgs, int32_t line,
                                const std::optional<std::vector<TypeRef>>& inferred /*= std::nullopt*/) {
    if (!packWitnessBounds.count(pack) && !packDropParams.count(pack)) return IrExpr{};
    const StructType* structType = table.lookupStruct(pack);
    if (!structType) return IrExpr{};
    std::vector<std::string> names;
    for (const StructField& f : structType->fields) names.push_back(f.name);
    std::vector<IrType> resolved;
    for (const TypeRef& t : typeArgs) resolved.push_back(resolveType(t, currentGenericTypeParams));
    IrTypeNamed type;
    type.name = pack;
    type.args = resolved;
    std::vector<TypeRef> built = constructionArgs(pack, typeArgs, inferred);
    OrderedMap<std::string, IrExpr> drops = packDrops(pack, built);
    std::vector<IrExpr> values = withDescriptors(pack, names, loweredFieldValues(*structType, {}, built, resolved, drops), typeArgs, line);
    appendDrops(drops, names, values);
    return make(arena, IrExprStructCtor{pack, names, values, make(arena, std::move(type))});
}

/** The answer to `value is Type` where the value's own type already gives it, or none. */
std::optional<bool> IrGenerator::staticIsCheck(const IrExpr& value, const std::string& typeName) {
    std::function<bool(const IrExpr&)> pure = [&](const IrExpr& expr) -> bool {
        switch (expr.kind()) {
            case IrExprKind::Var: return true;
            case IrExprKind::Member: return pure(cast<IrExprMember>(expr).target);
            case IrExprKind::TupleAccess: return pure(cast<IrExprTupleAccess>(expr).target);
            case IrExprKind::IntLiteral:
            case IrExprKind::DoubleLiteral:
            case IrExprKind::StringLiteral:
            case IrExprKind::BoolLiteral:
            case IrExprKind::CharLiteral:
                return true;
            default:
                return false;
        }
    };
    if (!pure(value)) return std::nullopt;
    IrType own = typeOf(value);
    bool dynamic = irIs<IrTypeAny>(own) || irIs<IrTypeVariant>(own) || irIs<IrTypeNullable>(own);
    if (const IrTypeNamed* n = irAs<IrTypeNamed>(own)) {
        dynamic = dynamic || table.lookupSpec(n->name) || table.lookupSlot(n->name) || !table.lookupStruct(n->name);
    }
    if (dynamic) return std::nullopt;
    TypeRefNamed askedRef;
    askedRef.name = typeName;
    IrType asked = resolveType(make(arena, std::move(askedRef)));
    if (irEquals(own, asked)) return true;
    if (const IrTypeNamed* n = irAs<IrTypeNamed>(own); n && table.lookupSpec(typeName)) return table.conformsTo(n->name, typeName);
    return false;
}

/** The symbol of a member declared in an `impl` on an aggregate builtin, or none. */
std::optional<std::string> IrGenerator::aggregateMemberSymbol(const IrType& type, const std::string& name) {
    std::string owner;
    switch (type.kind()) {
        case IrTypeKind::Array: owner = "Array"; break;
        case IrTypeKind::Map: owner = "Map"; break;
        case IrTypeKind::Set: owner = "Set"; break;
        // A tuple's members are specialized per shape (specializeTuples).
        case IrTypeKind::Tuple: {
            std::vector<TypeRef> shape;
            for (const IrType& e : irCast<IrTypeTuple>(type).elements) shape.push_back(typeRefOf(arena, e));
            owner = VariadicMonomorphizer::tupleMemberOwner(shape);
            break;
        }
        default:
            return std::nullopt;
    }
    // A type-level constant is bodyless too: the backend reads it from the value.
    if (table.lookupTypeStatic(owner, name)) return std::nullopt;
    std::optional<std::string> mangled = table.lookupMethod(owner, name);
    if (!mangled) return std::nullopt;
    // A bodyless member has no function to call: it stays a member access.
    const FunctionSymbol* f = table.lookupFunction(*mangled);
    if (!f || f->isBodyless) return std::nullopt;
    return mangled;
}

/** One step of an iterator walk, bound to the function that implements it. */
IrExpr IrGenerator::iteratorCall(const IrExpr& receiver, const std::string& method, const IrType& fallbackType) {
    const IrTypeNamed* owner = irAs<IrTypeNamed>(typeOf(receiver));
    std::optional<std::string> mangled = owner ? table.lookupMethod(owner->name, method) : std::nullopt;
    if (!mangled) return make(arena, IrExprMethodCall{receiver, method, {}, fallbackType});
    const FunctionSymbol* f = table.lookupFunction(*mangled);
    return call(*mangled, {receiver}, f ? f->returnType : fallbackType);
}

/** The nearest contextual value of [type], or none when none is in scope. */
IrExpr IrGenerator::contextualValueOf(const IrType& type) {
    for (size_t f = contextualValues.size(); f-- > 0;) {
        for (const IrExpr& v : contextualValues[f].values) {
            if (irEquals(typeOf(v), type)) return v;
        }
    }
    return IrExpr{};
}

/** The call `expr` reads as a member of a value a `with` block opened, or none. */
IrExpr IrGenerator::contextualCall(const ExprCall& expr, bool deliberateOnly /*= false*/) {
    std::string name = substringAfterLast(expr.callee, "__");
    for (size_t f = contextualValues.size(); f-- > 0;) {
        const ContextFrame& frame = contextualValues[f];
        if (deliberateOnly && !frame.prefersMembers) continue;
        for (const IrExpr& ctx : frame.values) {
            const IrTypeNamed* ct = irAs<IrTypeNamed>(typeOf(ctx));
            if (!ct) continue;
            // A member answers before a free function only when it is the call's own type or a `with` receiver.
            if (!frame.prefersMembers && ct->name != currentReceiverType) continue;
            // The member the call is written inside must not shadow itself.
            if (ct->name == currentReceiverType && name == currentMemberName) continue;
            std::optional<std::string> mangled = table.lookupMethod(ct->name, name);
            if (!mangled) continue;
            const FunctionSymbol* func = table.lookupFunction(*mangled);
            if (!func) continue;
            if (func->isBodyless || func->memberCallStyle == MemberCallStyle::PROPERTY) continue;
            // Reached as a member, so its arguments bind as a member's do.
            IrExpr receiver = ctx;
            std::vector<IrExpr> args{receiver};
            std::vector<IrExpr> rest = lowerMethodArguments(expr.args, *func, *mangled, [&] { return receiverDropSources(ct->name, receiver); });
            args.insert(args.end(), rest.begin(), rest.end());
            return call(*mangled, std::move(args), func->returnType);
        }
    }
    return IrExpr{};
}

}  // namespace azora
