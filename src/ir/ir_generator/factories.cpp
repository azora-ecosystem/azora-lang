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
        case IrTypeKind::Named: return (bool)table.lookupMethod(irCast<IrTypeNamed>(type).name, "oper[]");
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

/** Lower .[args; count] through a declared ctor or through array/buffer slots. */
IrExpr IrGenerator::lowerRepeatedConstruction(const Expr& construct, const Expr& count) {
    const ExprAlloc* alloc = as<ExprAlloc>(construct);
    const ExprInferredMember& head = cast<ExprInferredMember>(alloc ? alloc->value : construct);
    const ExprCall& init = *table.inferredConstructionCall(arena, head);
    IrExpr length = lowerExpr(count);
    // Collection sizes are Int on every backend. Check a wider count once
    // before narrowing it. A raw buffer already checks its own full width.
    if (irEquals(typeOf(length), IrTypes::longType()) && (!alloc || !init.args.empty())) {
        IrType wide = IrTypes::longType();
        IrExpr n = var("n", wide);
        IrExpr positive = make(arena, IrExprBinary{n, IrBinaryOp::GTE, make(arena, IrExprIntLiteral{0, wide}), IrTypes::boolean()});
        IrExpr fits = make(arena, IrExprBinary{n, IrBinaryOp::LTE, make(arena, IrExprIntLiteral{INT32_MAX, wide}), IrTypes::boolean()});
        IrExpr valid = make(arena, IrExprBinary{positive, IrBinaryOp::AND, fits, IrTypes::boolean()});
        std::string name = "__repeat_size_" + std::to_string(generatedFillFunctions.size());
        generatedFillFunctions.push_back(IrFunction{name, {{"n", wide}}, IrTypes::intType(),
            {make(arena, IrStmtAssert{valid, make(arena, IrExprStringLiteral{"repetition count out of range"})}),
             make(arena, IrStmtReturn{make(arena, IrExprNumCast{n, IrTypes::intType()})})}});
        length = call(name, {length}, IrTypes::intType());
    }
    IrType element, storage;
    const FunctionSymbol* literal = nullptr;
    IrTypeNamed owner{init.callee};
    // Generic destinations supply the element descriptor erased from the inferred call.
    std::vector<TypeRef> written = constructionArgs(init.callee, init.typeArgs, std::nullopt);
    for (const TypeRef& arg : written) owner.args.push_back(resolveType(arg, scopeTypeParams));
    if (alloc) {
        element = repeatedElementType(alloc->value);
        storage = make(arena, IrTypePointer{element, alloc->mutable_, table.lookupBufferSlots(head)});
    } else if (init.callee == Intrinsics::ARRAY) {
        element = owner.args.empty() ? IrTypes::any() : owner.args.front();
        storage = make(arena, IrTypeArray{element, std::nullopt});
    } else {
        std::string factory = ctorFactorySymbol(init.callee, (int)init.args.size() + 1, true);
        if (table.lookupFunction(factory)) {
            std::vector<IrExpr> args;
            if (IrExpr self = boundedSelf(init.callee, init.typeArgs, init.line)) args.push_back(self);
            for (const Expr& a : init.args) args.push_back(lowerKept(a));
            args.push_back(length);
            TypeRefNamed declared;
            declared.name = init.callee;
            declared.args = written;
            for (const IrExpr& d : memberDescriptorArgs(owner, factory, &declared, init.line)) args.push_back(d);
            return call(factory, std::move(args), make(arena, owner));
        }
        literal = table.lookupTypeStatic(owner.name, BRACKET_CONSTRUCTOR);
        element = literalFactoryTypes(arena, table, owner, *literal).first;
        storage = literal->params.front().second;
    }
    auto allocate = [&](IrExpr n) {
        if (alloc) return call("__allocBuffer", {n}, storage);
        std::vector<IrExpr> args{n};
        if (!literal && !written.empty()) {
            if (IrExpr described = describedElements(written.front())) args.push_back(described);
        }
        return call(Intrinsics::ARRAY_FILL, std::move(args), storage);
    };
    IrExpr slots;
    if (init.args.empty() && !literal) {
        slots = allocate(length);
    } else {
        // Lift the loop into an expression-sized helper. The count runs once,
        // and each iteration constructs a fresh element, even for owned packs.
        IrExpr value;
        if (init.args.empty()) value = defaultValueForType(element);
        else if (init.args.size() == 1) value = coerceToFloat(lowerKept(init.args.front()), element);
        else {
            const TypeRefNamed& type = cast<TypeRefNamed>(typeRefOf(arena, element));
            value = lowerCall(ExprCall{type.name, init.args, head.line, head.column, head.length, type.args});
        }
        if (literal) value = seenAsBound(value, irCast<IrTypeArray>(storage).element, element);
        IrType number = IrTypes::intType();
        IrExpr n = var("__repeat_count", number);
        IrExpr at = var("__repeat_at", number);
        IrExpr result = var("__repeat_slots", storage);
        IrExpr buffer = allocate(n);
        IrExpr more = make(arena, IrExprBinary{at, IrBinaryOp::LT, n, IrTypes::boolean()});
        IrExpr next = make(arena, IrExprBinary{at, IrBinaryOp::ADD, make(arena, IrExprIntLiteral{1}), number});
        std::vector<IrStmt> each{make(arena, IrStmtIndexAssign{result, at, value}),
                                 make(arena, IrStmtAssignment{"__repeat_at", next})};
        std::string name = "__repeat_" + currentTraceOwner.value_or("module") + "_" + std::to_string(generatedFillFunctions.size());
        IrFunction fill{name, {{"__repeat_count", number}}, storage,
                        {make(arena, IrStmtVarDecl{"__repeat_slots", storage, buffer}),
                         make(arena, IrStmtVarDecl{"__repeat_at", number, make(arena, IrExprIntLiteral{0})}),
                         make(arena, IrStmtWhile{more, std::move(each)}), make(arena, IrStmtReturn{result})}};
        std::vector<IrExpr> args{length};
        OrderedMap<std::string, IrType> captures;
        collectTraceCaptures(value, captures);
        collectTraceCaptures(buffer, captures);
        for (const auto& [key, type] : captures) {
            if (key == "__repeat_count" || key == "__null") continue;
            fill.refParams.add((int32_t)args.size());
            fill.params.emplace_back(key, type);
            args.push_back(var(key, type));
        }
        generatedFillFunctions.push_back(std::move(fill));
        slots = call(name, std::move(args), storage);
    }
    if (!literal) return slots;
    std::vector<IrExpr> args{slots};
    for (const IrExpr& d : factoryDescriptorArgs(literal->name, owner, init.line)) args.push_back(d);
    for (const IrExpr& d : factoryDropArgs(literal->name, owner)) args.push_back(d);
    return call(literal->name, std::move(args), make(arena, owner));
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
