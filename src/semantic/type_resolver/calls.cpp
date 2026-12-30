// TypeResolver: : resolveExprInner's
// `is Expr.Call` branch - `Array(…)`/`Tuple(…)`/`Byte(4)`, value calls,
// contextual members, pack construction (declared ctors and fields) and
// function calls with their type-argument inference.
#include "semantic/type_resolver.h"

#include "base/collections.h"
#include "base/failure.h"
#include "base/text.h"
#include "frontend/ast_util.h"
#include "frontend/ast_rewriter.h"
#include "ir/mangling.h"
#include "semantic/collection_arguments.h"
#include "semantic/member_types.h"
#include "semantic/type_function_evaluator.h"

#include <algorithm>
#include <unordered_set>

namespace azora {

namespace {

/** The only item of [items], or nullptr when there is none or more than one. */
TypeRef singleOrNull(const std::vector<TypeRef>* list) { return list && list->size() == 1 ? list->front() : TypeRef{}; }

}  // namespace

IrType TypeResolver::resolveCall(ExprCall& expr) {
    // `Array(a, b, c)` - what `arr![a, b, c]` expands to. An array is the
    // compiler's own aggregate, so making one needs no library and no import;
    // the library only declares what an array offers.
    if (expr.callee == Intrinsics::ARRAY && !expr.receiver) return resolveExpr(arrayCallLiteral(arena, expr));
    // `Tuple<A, B>(a, b)` is `(a, b)`, the stated arguments typing its elements
    // as a binding's type would.
    if (expr.callee == Intrinsics::TUPLE && !expr.receiver) {
        ExprTupleLit* literal = tupleCallLiteral(arena, expr);
        if (!literal) {
            errors.push_back("line " + str(expr.line) + ": a tuple has at least two elements, got " + str((long long)expr.args.size()));
            return IrType{};
        }
        if (!expr.typeArgs.empty()) {
            TypeRefNamed tuple;
            tuple.name = Intrinsics::TUPLE;
            tuple.args = expr.typeArgs;
            IrType stated = tryResolveType(make(arena, std::move(tuple)), expr.line);
            if (!stated) return IrType{};
            seedExpectedValue(literal, stated);
            IrType built = resolveExpr(literal);
            if (!built) return IrType{};
            if (!isCompatible(stated, adoptLiteralType(literal, built, stated))) {
                errors.push_back("line " + str(expr.line) + ": '" + shown(stated) + "' cannot be built from " + shown(built));
                return IrType{};
            }
            return stated;
        }
        if (auto expected = expectedCallResults.find(&expr); expected != expectedCallResults.end()) seedExpectedValue(literal, expected->second);
        IrType type = resolveExpr(literal);
        if (const TypeRefTuple* inferred = as<TypeRefTuple>(literal->contextualType)) expr.inferredTypeArgs = inferred->elements;
        return type;
    }
    // `Byte(4)` - a literal read at a width, not a call. The type says it is
    // written as a literal (`bridge pack Byte(IntLiteral)`), and `4` is already
    // one, so naming the width is the whole difference between this and `4`.
    if (IrType width = literalWidthOf(expr)) return width;
    // `Float4(1.0, 2.0, 3.0, 4.0)` - a SIMD vector built from its lanes.
    if (IrType vector = vectorCallee(expr)) return resolveVectorConstruction(expr, vector);
    if (expr.callee == "__purge" && expr.args.size() == 1) {
        const Expr& value = expr.args[0];
        // purge itself consumes ownership; callers do not spell take a second
        // time. Use the same alias/lifetime checks as every other move,
        // including use after destruction.
        const ExprIsolated* isolated = as<ExprIsolated>(value);
        if (isolated && isolated->op == OwnershipOp::TAKE) {
            resolveExpr(value);
        } else {
            ExprIsolated take;
            take.value = value;
            take.line = expr.line;
            take.op = OwnershipOp::TAKE;
            resolveOwnershipOp(*make(arena, std::move(take)));
        }
        return IrTypes::unit();
    }
    // `delay <ms>` parses as a call; it suspends like an `await`.
    if (expr.callee == "__delay") noteSuspension();
    // Value call `receiver(args)` - the receiver must be a function value.
    if (expr.receiver) {
        IrType recvType = resolveExpr(expr.receiver);
        if (const IrTypeFunction* function = irAs<IrTypeFunction>(recvType)) {
            const ExprIdentifier* named = as<ExprIdentifier>(expr.receiver);
            if (const VariableSymbol* v = named ? table.lookupVariable(named->name) : nullptr) return resolveNamedClosure(*v, named->name, expr);
            return resolveCallableArguments("callable value", *function, expr.args, expr.line);
        }
        for (const Expr& arg : expr.args) resolveExpr(arg);
        if (recvType && !irEquals(recvType, IrTypes::any())) {
            errors.push_back("line " + str(expr.line) + ": value of type '" + toString(recvType) + "' is not callable");
        }
        return IrTypes::any();
    }
    if (expr.callee == "__defaultLogLevel") return make(arena, IrTypeNamed{"LogLevel"});
    if (expr.callee == "__reflect") {
        errors.push_back("line " + str(expr.line) + ": reflect is compile-time-only and must be followed by .hasAnnot<D> or .annotMeta<D>");
        return IrType{};
    }
    if (parameterQuery(&expr, "__hasAnnot")) return IrTypes::boolean();
    if (expr.callee == "__hasAnnot" || expr.callee == "__annotMeta") {
        errors.push_back("line " + str(expr.line) + ": '" + (expr.callee == "__hasAnnot" ? "hasAnnot" : "annotMeta") +
                         "' is a compile-time-only property and must be used inside inline code");
        return IrType{};
    }
    // Struct construction: `Name(args)` where Name is a pack. Inside an impl,
    // `Self(…)` builds the type the impl is on - the same meaning `Self` already
    // has in a signature, now in expression position.
    std::string calleeName = selfToReceiver(expr.callee);
    // A member of a receiver in scope answers a bare call before a free
    // function or a pack of the same name: inside `impl Text` or `using anchor
    // { … }` the member is what was meant, and reaching past it to something
    // free would need the free one to be named.
    //
    // The exception is the member the call is written inside, which must not
    // shadow itself - that is what lets `Label(value)` in `func Label[self:
    // Self!](…)` still build the pack.
    std::string contextualCallee = substringAfterLast(expr.callee, "__");
    for (auto frame = contextualValues.rbegin(); frame != contextualValues.rend(); ++frame) {
        for (const auto& [ctxExpr, ctxType] : frame->values) {
            const IrTypeNamed* named = irAs<IrTypeNamed>(ctxType);
            if (!named) continue;
            // A member answers before a free function when it belongs to the
            // type the call is written in, or to a receiver a `with` opened.
            // Anything else in scope is incidental, and reaching into it would
            // change what an ordinary call means.
            if (!frame->prefersMembers && currentReceiverType != named->name) continue;
            if (currentReceiverType == named->name && currentMemberName == contextualCallee) continue;
            std::optional<std::string> mangled = table.lookupMethod(named->name, contextualCallee);
            if (!mangled) continue;
            // Only a member that is really there and really callable: a
            // requirement no implementation answered, or a property, is not
            // what a call with arguments was reaching for.
            const FunctionSymbol* member = table.lookupFunction(*mangled);
            if (!member) continue;
            if (member->isBodyless || member->memberCallStyle == MemberCallStyle::PROPERTY) continue;
            // The receiver a `with` opened was named to be reached into, and
            // that is what `with` is for. `self` was not: a method is the
            // receiver's as much as a field is, so calling one bare reads as a
            // free function and hides which object it acts on.
            if (!frame->prefersMembers) {
                errors.push_back("line " + str(expr.line) + ": '" + contextualCallee + "' is a member of " + named->name + " - write 'self." +
                                 contextualCallee + "(…)'");
                return IrType{};
            }
            return resolveExpr(make(arena, ExprMethodCall{ctxExpr, contextualCallee, expr.args, expr.line, expr.column}));
        }
    }
    if (const StructType* structType = table.lookupStruct(calleeName)) return resolveConstruction(expr, *structType, calleeName);
    return resolveFunctionCall(expr);
}

/** Calls whose callee names a struct: construction. */
IrType TypeResolver::resolveConstruction(ExprCall& expr, const StructType& structType, const std::string& calleeName) {
    // `HashSet<Double>()` is checked against the pack's `where` clause as the
    // type `HashSet<Double>` written anywhere is: by `BoundChecker`, which reads
    // every written type. A declared `ctor` answers before the fields do: it
    // takes the arguments it declared rather than one per field, and yields
    // whatever it says it yields. One that reads a receiver from scope only
    // applies where that receiver is in scope, so the same name still
    // constructs the pack everywhere else.
    // A named argument or a trailing block may fill a slot past one left to
    // its default, so the count written says nothing about which parameters it
    // reaches. Any factory found tells how many there are, and that one binds
    // them all.
    const FunctionSymbol* probe = nullptr;
    for (size_t arity = expr.args.size(); arity <= expr.args.size() + 8 && !probe; arity++) {
        probe = table.lookupFunction("__ctor_" + calleeName + "_" + str((long long)arity));
    }
    // A variadic ctor's last parameter takes however many arguments are left,
    // so it answers a call *wider* than its own arity - `.(1, 2, 3)` reaches
    // `ctor .(...args: T)`, which has one.
    for (size_t arity = expr.args.size(); arity >= 1 && !probe; arity--) {
        const FunctionSymbol* found = table.lookupFunction("__ctor_" + calleeName + "_" + str((long long)arity));
        if (found && found->isVariadic) probe = found;
    }
    // `ctor .()` answers a call that writes no arguments, ahead of a ctor whose
    // parameters all have defaults. It yields the value it fills, which is
    // typed as the fields below type it.
    bool receiverOnly = expr.args.empty() && receiverOnlyCtorSymbol(calleeName, table).has_value();
    const FunctionSymbol* factory = nullptr;
    if (probe && !receiverOnly) {
        factory = table.lookupFunction("__ctor_" + calleeName + "_" + str((long long)probe->paramNames.size() - probe->contextualParams));
        if (!factory) factory = probe;
    }
    IrTypeNamed owner;
    owner.name = calleeName;
    for (const TypeRef& arg : expr.typeArgs) owner.args.push_back(IrTypes::resolve(arena, arg));
    for (const TypeRef& arg : expr.typeArgs) {
        const TypeRefConst* constant = as<TypeRefConst>(arg);
        owner.constArgs.push_back(constant ? std::optional<int64_t>(constant->value) : std::nullopt);
    }
    IrTypeNamed* ownerType = make(arena, std::move(owner));
    if (receiverOnly) {
        std::string symbol = *receiverOnlyCtorSymbol(calleeName, table);
        const FunctionSymbol* constructor = table.lookupFunction(symbol);
        if (!constructor) failWith(FailureKind::NullPointer, "");
        if (!irEquals(constructor->returnType, IrTypes::unit())) return instantiateMember(arena, table, *ownerType, *constructor).returnType;
    }
    std::optional<FunctionSymbol> typedFactory;
    if (factory) typedFactory = instantiateMember(arena, table, *ownerType, *factory);
    // `Bag(4, 5, 6)` is the `Bag<Int>` its arguments make it, as `Box(7)` is:
    // a declared ctor binds the pack's parameters from what it is given.
    bool infers = factory && expr.typeArgs.empty() && !structType.typeParams.empty();
    OrderedSet<std::string> ownerParams;
    for (const std::string& p : structType.typeParams) ownerParams.add(p);
    // What each written argument says of a parameter, those with a stated
    // type first, so `Bag(5, n)` with `n: Long` reads `T` as `Long`.
    struct Sighting {
        TypeRef pattern;
        IrType actual;
        bool literal;
    };
    std::vector<Sighting> sightings;
    expr.inferredTypeArgs = std::nullopt;
    // A ctor's `where` clause is decided for the type arguments this
    // construction chooses, as a generic call's is: the written ones here,
    // the inferred ones once the arguments are read.
    if (factory && factory->whereClause && !infers && !constructorConstraintHolds(*ownerType, factory->whereClause, expr.line)) return IrType{};
    if (typedFactory) {
        const FunctionSymbol& typed = *typedFactory;
        bool scoped = true;
        for (int32_t i = 0; i < typed.contextualParams && (size_t)i < typed.params.size(); i++) {
            const IrType& t = typed.params[(size_t)i].second;
            bool inScope = std::any_of(contextualValues.begin(), contextualValues.end(), [&](const ContextFrame& frame) {
                return std::any_of(frame.values.begin(), frame.values.end(), [&](const auto& value) { return irEquals(value.second, t); });
            });
            if (!inScope) {
                scoped = false;
                break;
            }
        }
        if (scoped) {
            if (!requireReactiveCaller(typed, expr.line)) return IrType{};
            // Each argument is resolved against the parameter it fills, so a
            // block passed for `children: Anchor&.() -> R` learns the receiver
            // it is to inherit.
            std::optional<std::vector<Expr>> slots = bindCtorArguments(expr, typed);
            if (!slots) return IrType{};
            int64_t lastIndex = (int64_t)typed.params.size() - 1;
            std::vector<IrType> earlier;
            std::vector<CallBorrow> borrows;
            std::vector<ActiveBorrow> borrowedBefore = pendingBorrows;
            for (size_t i = 0; i < slots->size(); i++) {
                const Expr& argument = (*slots)[i];
                int64_t parameterIndex = typed.contextualParams + (int64_t)i;
                bool variadicSlot = typed.isVariadic && parameterIndex >= lastIndex;
                int64_t at = variadicSlot ? lastIndex : parameterIndex;
                IrType parameterType = at >= 0 && at < (int64_t)typed.params.size() ? typed.params[(size_t)at].second : IrType{};
                IrType expected = parameterType;
                if (variadicSlot) {
                    const IrTypeArray* array = irAs<IrTypeArray>(parameterType);
                    expected = array ? array->element : IrType{};
                }
                // A parameter nobody wrote still takes its default, and that
                // default is an expression the call site will lower - so it is
                // typed here like any other.
                Expr value = argument;
                if (!value) {
                    if (const Expr* fallback = typed.defaults.get((int32_t)parameterIndex)) value = *fallback;
                }
                if (!value) {
                    // A variadic parameter is the last one and takes however
                    // many arguments are left, none included: `ArrayList<T>()`
                    // is an empty list, not a call missing its argument.
                    if (typed.isVariadic && parameterIndex == lastIndex) continue;
                    errors.push_back("line " + str(expr.line) + ": '" + expr.callee + "' has no argument for '" +
                                     azora::at(typed.paramNames, parameterIndex) + "' and it has no default");
                    return IrType{};
                }
                if (infers && !variadicSlot && argument && CollectionArguments::needsContext(*this, argument)) {
                    auto pattern = [&](size_t j) {
                        size_t pos = j + typed.contextualParams;
                        return pos < factory->paramTypeRefs.size() ? factory->paramTypeRefs[pos] : TypeRef{};
                    };
                    if (auto known = CollectionArguments::expected(*this, i, *slots, earlier, ownerParams, pattern)) expected = known;
                }
                IrType actual = resolveContextualArgument(value, expected);
                if (!actual) return IrType{};
                if (infers) earlier.push_back(actual);
                if (infers && argument && (size_t)at < factory->paramTypeRefs.size()) {
                    TypeRef pattern = factory->paramTypeRefs[(size_t)at];
                    if (variadicSlot) {
                        const TypeRefArray* array = as<TypeRefArray>(pattern);
                        if (array) pattern = array->element;
                    }
                    bool literal = isUntypedLiteral(argument);
                    if (pattern) sightings.push_back(Sighting{pattern, actual, literal});
                }
                int32_t index = (int32_t)parameterIndex;
                if (!typed.sharedParams.contains(index) && !typed.exclusiveParams.contains(index) && !typed.returnedParams.contains(index)) {
                    checkArgumentTransfer(value, actual, typed, index, expr.line, true);
                }
                if (std::optional<CallBorrow> borrow = callBorrow(argument, index, typed)) borrows.push_back(*borrow);
                if (expected && !isCompatible(expected, adoptLiteralType(value, actual, expected))) {
                    errors.push_back("line " + str(expr.line) + ": arg " + str((long long)i + 1) + " of '" + expr.callee + "': expected " +
                                     shown(expected) + ", got " + shown(actual));
                }
            }
            checkCallBorrowsApart(borrows, expr.callee, expr.line, borrowedBefore);
            callChanges(borrows, expr.callee, expr.line);
            if (infers) {
                Bindings bindings;
                for (bool literalsToo : {false, true}) {
                    for (const Sighting& seen : sightings) {
                        if (seen.literal == literalsToo) unifyTypeArguments(seen.pattern, seen.actual, ownerParams, bindings);
                    }
                }
                std::vector<TypeRef> args;
                bool allBound = true;
                for (const std::string& p : structType.typeParams) {
                    TypeRef single = singleOrNull(bindings.get(p));
                    if (!single) allBound = false;
                    args.push_back(single);
                }
                if (allBound) {
                    IrTypeNamed inferredOwner;
                    inferredOwner.name = calleeName;
                    for (const TypeRef& arg : args) {
                        inferredOwner.args.push_back(IrTypes::resolve(arena, arg));
                        inferredOwner.constArgs.push_back(std::nullopt);
                    }
                    if (factory->whereClause && !constructorConstraintHolds(inferredOwner, factory->whereClause, expr.line)) return IrType{};
                    FunctionSymbol retyped = instantiateMember(arena, table, inferredOwner, *factory);
                    expr.inferredTypeArgs = std::move(args);
                    table.semanticFacts.callable(Expr(&expr), retyped);
                    table.stability.constructor(retyped.name, calleeName, expr.line, expr.column);
                    return retyped.returnType;
                }
            }
            table.semanticFacts.callable(Expr(&expr), typed);
            table.stability.constructor(typed.name, calleeName, expr.line, expr.column);
            return typed.returnType;
        }
    }
    if (structType.isBridge) {
        errors.push_back("line " + str(expr.line) + ": compiler bridge pack '" + expr.callee + "' cannot be constructed directly");
        return IrType{};
    }
    if (structType.isUnion) {
        requireUnsafeForUnion(calleeName, expr.line);
        return resolveUnionCtor(expr, structType);
    }
    const std::vector<StructField>& fields = structType.fields;
    if (expr.args.size() > fields.size()) {
        errors.push_back("line " + str(expr.line) + ": '" + expr.callee + "' has " + str((long long)fields.size()) + " fields, got " +
                         str((long long)expr.args.size()) + " arguments");
        return IrType{};
    }
    // Named and positional arguments mix freely: a named argument goes to its
    // own field, and a positional one fills the leftmost field no name has
    // claimed. `Size(width: 2, 3)` and `Size(2, height: 3)` both mean the same.
    // Which fields this construction left to their default. A default may be
    // written in terms of the fields before it, and only here is it known what
    // those hold.
    std::unordered_set<size_t> defaulted;
    std::vector<Expr> effectiveArgs;
    if (std::any_of(expr.args.begin(), expr.args.end(), [](const Expr& a) { return is<ExprNamedArg>(a); })) {
        std::vector<Expr> slots(fields.size());
        for (const Expr& argument : expr.args) {
            const ExprNamedArg* named = as<ExprNamedArg>(argument);
            if (!named) continue;
            auto field = std::find_if(fields.begin(), fields.end(), [&](const StructField& f) { return f.name == named->name; });
            if (field == fields.end()) {
                errors.push_back("line " + str(expr.line) + ": '" + expr.callee + "' has no field '" + named->name + "'");
                return IrType{};
            }
            size_t index = (size_t)(field - fields.begin());
            if (slots[index]) {
                errors.push_back("line " + str(expr.line) + ": field '" + named->name + "' given twice in '" + expr.callee + "'");
                return IrType{};
            }
            slots[index] = named->value;
        }
        size_t next = 0;
        for (const Expr& argument : expr.args) {
            if (is<ExprNamedArg>(argument)) continue;
            while (next < slots.size() && slots[next]) next++;
            if (next >= slots.size()) {
                errors.push_back("line " + str(expr.line) + ": too many arguments for '" + expr.callee + "'");
                return IrType{};
            }
            slots[next] = argument;
        }
        for (size_t index = 0; index < fields.size(); index++) {
            Expr value = slots[index];
            if (!value) {
                defaulted.insert(index);
                value = fields[index].default_;
            }
            if (!value) {
                errors.push_back("line " + str(expr.line) + ": missing field '" + fields[index].name + "' in '" + expr.callee + "' (no default)");
                return IrType{};
            }
            effectiveArgs.push_back(value);
        }
    } else {
        // Positional - pad omitted trailing fields with their defaults (`Pack<T>()`).
        effectiveArgs = expr.args;
        for (size_t i = expr.args.size(); i < fields.size(); i++) {
            const Expr& d = fields[i].default_;
            if (!d) {
                errors.push_back("line " + str(expr.line) + ": missing field '" + fields[i].name + "' in '" + expr.callee + "' (no default)");
                return IrType{};
            }
            defaulted.insert(i);
            effectiveArgs.push_back(d);
        }
    }
    // `Box(7)` is a `Box<Int>`: what the call does not state, its arguments
    // do, through the fields they fill. Arguments typed on their own go first,
    // so a literal does not decide what a typed argument says.
    OrderedSet<std::string> typeParamSet;
    for (const std::string& p : structType.typeParams) typeParamSet.add(p);
    Bindings bindings;
    for (size_t i = 0; i < structType.typeParams.size() && i < expr.typeArgs.size(); i++) {
        if (!isHole(expr.typeArgs[i])) bindings.set(structType.typeParams[i], {expr.typeArgs[i]});
    }
    // With every type argument stated, what a field expects is known before its value is.
    IrTypeNamed statedPack{structType.name};
    for (const TypeRef& stated : expr.typeArgs) {
        if (isHole(stated)) break;
        statedPack.args.push_back(IrTypes::resolve(arena, stated));
    }
    std::vector<IrType> argTypes(effectiveArgs.size());
    std::vector<CallBorrow> borrows;
    std::vector<ActiveBorrow> borrowedBefore = pendingBorrows;
    for (size_t i = 0; i < effectiveArgs.size(); i++) {
        const Expr& argument = effectiveArgs[i];
        const IrType& fieldType = fields[i].type;
        // Storing a closure in a field escapes it - but only where the field
        // says it keeps the callable. A callable type is non-escaping by
        // default (§4.7), and a field that merely holds one for the life of a
        // value it is itself part of outlives nothing the closure borrowed.
        IrType argType;
        if (defaulted.count(i)) {
            // The default came from the declaration, so the fields it may name
            // are the ones declared before it - the same scope it was checked
            // in there.
            table.pushScope();
            for (size_t j = 0; j < i; j++) {
                VariableSymbol earlier;
                earlier.name = fields[j].name;
                earlier.type = fields[j].type;
                earlier.mutable_ = false;
                table.defineVariable(std::move(earlier));
            }
            Finally pop{[&] { table.popScope(); }};
            argType = resolveContextualArgument(argument, fieldType);
        } else {
            IrType expected = fieldTypeIn(structType, statedPack, fields[i]);
            if (statedPack.args.size() < structType.typeParams.size() && CollectionArguments::needsContext(*this, argument)) {
                auto pattern = [&](size_t j) { return defaulted.count(j) ? TypeRef{} : fields[j].typeRef; };
                if (auto known = CollectionArguments::expected(*this, i, effectiveArgs, argTypes, typeParamSet, pattern, bindings)) expected = known;
            }
            argType = resolveContextualArgument(argument, expected);
        }
        if (!argType) return IrType{};
        argTypes[i] = argType;
        if (!defaulted.count(i) && !lentOrNone(fields[i].typeRef)) {
            // A plain pack purges its pointer fields automatically. A custom
            // destructor manages those fields itself and may only view them.
            if (irIs<IrTypePointer>(fieldType) && !structType.isBridge && !table.lookupMethod(structType.name, "dtor")) {
                Expr source = argument;
                while (const auto* group = as<ExprGrouping>(source)) source = group->expr;
                if (const auto* id = as<ExprIdentifier>(source)) {
                    const auto* local = table.lookupLocal(id->name);
                    if (local && !givenParameters.contains(local)) {
                        errors.push_back("line " + str(expr.line) + ": cannot store pointer '" + id->name +
                                         "' in another owner; transfer ownership with 'take " + id->name + "'");
                    }
                }
            }
            checkByValueTransfer(argument, argType, expr.line, true);
        }
        // A field declared `T!` or `T&` borrows what it is given, as a
        // parameter does, and for as long as the value it is part of lives.
        const TypeRefReference* reference = as<TypeRefReference>(fields[i].typeRef);
        const ExprIsolated* written = as<ExprIsolated>(argument);
        bool writtenBorrow = written && isBorrow(written->op);
        bool borrowingField = reference && (reference->kind == RefKind::MUTABLE || reference->kind == RefKind::BORROWED);
        if (!defaulted.count(i) && written && (written->op == OwnershipOp::TAKE || written->op == OwnershipOp::LEND)) {
            borrows.push_back(CallBorrow{argument, fields[i].name, false, written->op, held.changes.size()});
        } else if (!defaulted.count(i) && (writtenBorrow || borrowingField)) {
            bool exclusive = (writtenBorrow && written->op == OwnershipOp::BORROW) || (reference && reference->kind == RefKind::MUTABLE) ||
                             lendsMutably(writtenBorrow ? written->value : argument);
            borrows.push_back(CallBorrow{argument, fields[i].name, exclusive, std::nullopt, held.changes.size()});
        }
        if (structType.typeParams.empty() && !isCompatible(fieldType, adoptLiteralType(argument, argType, fieldType))) {
            errors.push_back("line " + str(expr.line) + ": field '" + fields[i].name + "' of '" + expr.callee + "': expected " + shown(fieldType) +
                             ", got " + shown(argType));
        }
    }
    checkCallBorrowsApart(borrows, expr.callee, expr.line, borrowedBefore);
    for (const CallBorrow& borrow : borrows) {
        if (!borrow.gives) borrowingFields[&expr].push_back({*borrow.parameter, borrow.value});
    }
    if (structType.typeParams.empty()) return make(arena, IrTypeNamed{structType.name});
    for (bool literalsToo : {false, true}) {
        for (size_t i = 0; i < effectiveArgs.size(); i++) {
            const Expr& argument = effectiveArgs[i];
            bool untyped = isUntypedLiteral(argument);
            if (untyped != literalsToo || defaulted.count(i)) continue;
            const TypeRef& written = fields[i].typeRef;
            if (!written || !argTypes[i]) continue;
            unifyTypeArguments(written, argTypes[i], typeParamSet, bindings);
        }
    }
    // Each field is checked as the arguments made it: a `Box<Int>` holds an
    // `Int`, whether the call said so or the call's arguments did.
    for (size_t i = 0; i < effectiveArgs.size(); i++) {
        if (defaulted.count(i)) continue;
        const TypeRef& written = fields[i].typeRef;
        if (!written) continue;
        if (mentionsUnbound(written, typeParamSet, bindings)) continue;
        IrType expected = IrTypes::resolve(arena, substituteTypeParams(written, bindings));
        // Inside generic code a binding can itself be a type parameter, which
        // the argument holds erased: neither side names a type to compare yet.
        if (namesTypeParameter(expected)) continue;
        const IrType& actual = argTypes[i];
        if (!actual) continue;
        if (!isCompatible(expected, adoptLiteralType(effectiveArgs[i], actual, expected))) {
            errors.push_back("line " + str(expr.line) + ": field '" + fields[i].name + "' of '" + expr.callee + "': expected " + shown(expected) +
                             ", got " + shown(actual));
        }
    }
    // The type arguments ride along so a later field read knows what a
    // generic pack's erased slot actually holds. Left unstated when one could
    // not be told, rather than guessed.
    std::vector<TypeRef> args;
    bool anyUnknown = false;
    for (const std::string& p : structType.typeParams) {
        TypeRef single = singleOrNull(bindings.get(p));
        if (!single) anyUnknown = true;
        args.push_back(single);
    }
    // `Box(value)` is the `Box<T>` its arguments make it, and answers to the
    // pack's bounds as the written type does.
    if (expr.typeArgs.empty() && !anyUnknown) {
        OrderedSet<std::string> tpSet = currentFuncTypeParams;
        if (currentReceiverType) {
            if (const StructType* receiver = table.lookupStruct(*currentReceiverType)) {
                for (const std::string& p : receiver->typeParams) tpSet.add(p);
            }
        }
        TypeRefNamed instantiated;
        instantiated.name = structType.name;
        instantiated.args = args;
        validateGenericInstantiation(make(arena, std::move(instantiated)), tpSet, expr.line);
    }
    // Generic code building one from its own type parameters' values answers
    // for them (a written `Box<U>(x)` is BoundChecker's).
    if (expr.typeArgs.empty()) {
        std::vector<PassedArgument> passed;
        for (size_t i = 0; i < effectiveArgs.size(); i++) {
            if (defaulted.count(i)) continue;
            if (i < fields.size() && fields[i].typeRef) passed.push_back(PassedArgument{fields[i].typeRef, effectiveArgs[i], argTypes[i]});
        }
        const TopLevelPack* declaration = genericDeclaration(structType.name);
        checkPassedOn(structType.name, structType.typeParams, declaration ? declaration->whereClause : Expr{}, passed,
                      concretelyBound(structType.typeParams, bindings), expr.line, true);
    }
    // `Box(7)` is `Box<Int>(7)` from here on, as `wrap(4)` is `wrap<Int>(4)`:
    // what a member's bound on `T` is described with is read from this.
    if (expr.typeArgs.empty() && !anyUnknown) {
        expr.inferredTypeArgs = args;
    } else {
        expr.inferredTypeArgs = std::nullopt;
    }
    IrTypeNamed built;
    built.name = structType.name;
    if (!anyUnknown) {
        for (const TypeRef& arg : args) built.args.push_back(IrTypes::resolve(arena, arg));
    }
    return make(arena, std::move(built));
}

/** A call of the closure [v], which the call names as [name]. */
IrType TypeResolver::resolveNamedClosure(const VariableSymbol& v, const std::string& name, ExprCall& expr) {
    const IrTypeFunction& type = irCast<IrTypeFunction>(v.type);
    // A closure's ABI is the one at its definition. A call through
    // (T) -> U must use those same parameter and result types.
    if (v.declaredRef && mentionsOwnTypeParameter(v.declaredRef, currentFuncTypeParams)) noteComputed();
    IrType result = resolveCallableArguments(name, type, expr.args, expr.line);
    closureChanges(&v, name, type, expr.args, expr.line);
    return result;
}

/** Calls whose callee names a function. */
IrType TypeResolver::resolveFunctionCall(ExprCall& expr) {
    if (const auto* group = program ? program->importedChoices.get(expr.callee) : nullptr) {
        // Probe the normal argument checker on separate nodes and scopes.
        // Defaults, labels, literal widths and generic inference follow the
        // same rules as a named import. Only the selected call can move a value.
        std::vector<std::pair<std::string, std::string>> matches;
        for (const auto& candidate : group->candidates) {
            const auto* symbol = table.lookupFunction(candidate.second);
            if (!symbol) {
                errors.push_back("line " + str(expr.line) + ": " + group->diagnostic);
                return {};
            }
            if (expr.typeArgs.size() > symbol->typeParams.size()) continue;
            SymbolTable scope = table;
            TypeResolver trial(arena, scope);
            trial.program = program;
            trial.currentReceiverType = currentReceiverType;
            trial.currentModule = currentModule;
            trial.currentFuncTypeParams = currentFuncTypeParams;
            trial.contextualValues = contextualValues;
            // Applicability is determined by the arguments. The real call
            // below still checks permission to use unsafe or test-only code.
            trial.unsafeContext = true;
            trial.testContext = true;
            trial.reactiveContext = reactiveContext;
            trial.asyncContext = asyncContext;
            AstRewriter copy(arena);
            ExprCall& call = cast<ExprCall>(copy.expr(Expr(&expr)));
            call.callee = candidate.second;
            if (auto expected = expectedCallResults.find(&expr); expected != expectedCallResults.end()) {
                trial.expectedCallResults[&call] = expected->second;
            }
            if (trial.resolveFunctionCall(call) && trial.errors.empty()) matches.push_back(candidate);
        }
        if (matches.empty()) {
            errors.push_back("line " + str(expr.line) + ": no imported overload of '" + group->spelling + "' accepts these arguments");
            return {};
        }
        if (matches.size() != 1) {
            std::string message = group->diagnostic;
            if (group->candidates.size() > 2) {
                std::vector<std::string> modules;
                for (const auto& match : matches) modules.push_back("'" + match.first + "'");
                message = "'" + group->spelling + "' is ambiguous: matching declarations in " + join(modules, ", ");
            }
            errors.push_back("line " + str(expr.line) + ": " + message);
            return {};
        }
        expr.callee = matches.front().second;
    }
    const FunctionSymbol* func = table.lookupFunction(expr.callee);
    IrType selectedArgument;
    if (!func && contains(expr.callee, "__") && expr.args.size() == 1) {
        std::string prefix = expr.callee + "__spec_";
        std::vector<const FunctionSymbol*> candidates;
        for (const auto& [name, candidate] : table.functions) {
            if (startsWith(name, prefix) && candidate->params.size() == 1) candidates.push_back(candidate.get());
        }
        if (!candidates.empty()) {
            selectedArgument = resolveExpr(expr.args.front());
            if (!selectedArgument) return {};
            for (const auto* candidate : candidates) {
                if (!irEquals(candidate->params.front().second, selectedArgument)) continue;
                if (func) {
                    errors.push_back("line " + str(expr.line) + ": ambiguous implementation of '" + sourceSymbol(expr.callee) + "'");
                    return {};
                }
                func = candidate;
            }
            if (!func) {
                errors.push_back("line " + str(expr.line) + ": no implementation of '" + sourceSymbol(expr.callee) + "' takes " + shown(selectedArgument));
                return {};
            }
            expr.callee = func->name;
        }
    }
    // A closure in scope hides a function of its name. The call is written as
    // one of a value from here on, so no later pass finds the function.
    if (const VariableSymbol* closure = func ? table.lookupLocal(expr.callee) : nullptr; closure && irIs<IrTypeFunction>(closure->type)) {
        expr.receiver = make(arena, ExprIdentifier{expr.callee, expr.line, expr.column, expr.length});
        expr.callee.clear();
        expr.inferredTypeArgs = std::nullopt;
        return resolveCall(expr);
    }
    // `convert::toString(x)` is a compiler builtin (special-cased in CTCE and
    // every backend); it stringifies any value. A program's own `toString` is
    // an ordinary function with its own signature.
    if (!func && symbolDenotes(expr.callee, Intrinsics::TO_STRING)) {
        for (const Expr& arg : expr.args) {
            if (!resolveExpr(arg)) return IrType{};
        }
        return IrTypes::string();
    }
    if (func) table.semanticFacts.callable(Expr(&expr), *func);
    if (!func) {
        // Maybe a lambda stored in a variable. Calling it reads it, so a nested
        // lambda captures it the way it would capture any other value it names
        // - `content(index)` inside a child block needs `content` in that
        // block's environment.
        const VariableSymbol* v = table.lookupVariable(expr.callee);
        if (v && (irIs<IrTypeFunction>(v->type) || irEquals(v->type, IrTypes::any()))) checkCapture(expr.callee, expr.line);
        if (v) checkHeldBorrow(expr.callee, expr.line);
        if (v && irIs<IrTypeFunction>(v->type)) return resolveNamedClosure(*v, expr.callee, expr);
        // A function value whose concrete type was erased to `Any` (e.g. a loop
        // variable over `Array<(Int) -> Int>`, whose element type erases).
        // Trust it is callable; the result type is unknown.
        if (v && irEquals(v->type, IrTypes::any())) {
            for (const Expr& arg : expr.args) {
                if (!resolveExpr(arg)) return IrType{};
            }
            return IrTypes::any();
        }
        // Inside `using value { … }`, a bare call may be an extension method on
        // a contextual value: `using c { bump() }` == `c.bump()`. A
        // scope-qualified call reaches its contextual receiver too: `yield(1)`
        // names the member `yield`, and the scope only says where it was
        // declared, not what it is called on.
        std::string contextualName = substringAfterLast(expr.callee, "__");
        for (auto frame = contextualValues.rbegin(); frame != contextualValues.rend(); ++frame) {
            for (const auto& [ctxExpr, ctxType] : frame->values) {
                const IrTypeNamed* named = irAs<IrTypeNamed>(ctxType);
                if (named && table.lookupMethod(named->name, contextualName)) {
                    return resolveExpr(make(arena, ExprMethodCall{ctxExpr, contextualName, expr.args, expr.line, expr.column}));
                }
            }
        }
        // A spec says what a value can do, not how to make one, so it has no
        // constructor; the types that implement it do.
        if (table.lookupSpec(expr.callee)) {
            std::vector<std::string> implementers;
            for (const TraitConformance& conformance : table.allConformances()) {
                if (conformance.contractName != expr.callee || !table.lookupStruct(conformance.typeName)) continue;
                std::string name = sourcePackTypeName(conformance.typeName);
                if (!contains(implementers, name)) implementers.push_back(name);
            }
            std::string message = "line " + str(expr.line) + ": '" + sourceSymbol(expr.callee) + "' is a spec, and a spec cannot be constructed";
            if (!implementers.empty()) {
                std::vector<std::string> quoted;
                for (const std::string& name : implementers) quoted.push_back("'" + name + "'");
                message += "; construct a type that implements it, such as " + join(quoted, " or ");
            }
            errors.push_back(message);
            return IrType{};
        }
        reportUndefined(expr.callee, SemanticSymbolNamespace::FUNCTION, expr.line, expr.column, expr.length);
        return IrType{};
    }
    if (func->isUnsafe && !unsafeContext) {
        errors.push_back("line " + str(expr.line) + ": call to unsafe '" + expr.callee + "' requires an unsafe block or unsafe function");
        return IrType{};
    }
    // One whose body is a value was put in place of the call before anything is typed; one that takes a block is after.
    bool takesBlock = std::any_of(func->params.begin(), func->params.end(), [](const auto& p) {
        const IrTypeFunction* callable = irAs<IrTypeFunction>(p.second);
        return callable && callable->isInline;
    });
    if (func->isInline && !func->isBridge && !func->typeParams.empty() && !takesBlock && !inInlineFunction) {
        errors.push_back("line " + str(expr.line) + ": '" + sourceSymbol(expr.callee) + "' is inline and has a type parameter, so where its value " +
                         "is used, its body has to be that value; take 'inline' off it, or move what else it does to a function it calls");
        return IrType{};
    }
    bool printCall = func->isBridge && !func->isForeign &&
                     (symbolDenotes(expr.callee, Intrinsics::PRINTLN) || symbolDenotes(expr.callee, Intrinsics::PRINT));
    if (!requireReactiveCaller(*func, expr.line)) return IrType{};
    if (!requireTestCaller(func->name, expr.line)) return IrType{};
    // Named and positional arguments mix freely at a call, as they do at a
    // constructor: a named one takes its parameter, a positional one fills the
    // leftmost parameter no name has claimed.
    std::vector<Expr> callArgs = func->isVariadic ? expr.args : bindTrailingLambda(expr.args, func->params, 0);
    std::vector<Expr> effectiveArgs;
    if (std::any_of(callArgs.begin(), callArgs.end(), [](const Expr& a) { return is<ExprNamedArg>(a); }) && !func->paramNames.empty()) {
        std::vector<Expr> slots(func->paramNames.size());
        for (const Expr& argument : callArgs) {
            const ExprNamedArg* named = as<ExprNamedArg>(argument);
            if (!named) continue;
            auto found = std::find(func->paramNames.begin(), func->paramNames.end(), named->name);
            if (found == func->paramNames.end()) {
                errors.push_back("line " + str(expr.line) + ": '" + expr.callee + "' has no parameter '" + named->name + "'");
                return IrType{};
            }
            size_t index = (size_t)(found - func->paramNames.begin());
            if (slots[index]) {
                errors.push_back("line " + str(expr.line) + ": parameter '" + named->name + "' given twice");
                return IrType{};
            }
            slots[index] = named->value;
        }
        size_t next = 0;
        for (const Expr& argument : callArgs) {
            if (is<ExprNamedArg>(argument)) continue;
            while (next < slots.size() && slots[next]) next++;
            if (next >= slots.size()) {
                errors.push_back("line " + str(expr.line) + ": too many arguments for '" + expr.callee + "'");
                return IrType{};
            }
            slots[next] = argument;
        }
        // A gap is the parameter's default, not a missing argument.
        // Substituting the default expression keeps the list positional, so
        // every check below still lines argument `i` up with parameter `i`.
        // Gaps with no default stay null and are caught by the arity check.
        for (size_t i = 0; i < slots.size(); i++) {
            if (slots[i]) {
                effectiveArgs.push_back(slots[i]);
            } else if (const Expr* fallback = func->defaults.get((int32_t)i)) {
                if (*fallback) effectiveArgs.push_back(*fallback);
            }
        }
    } else {
        effectiveArgs = callArgs;
    }
    // Check arg count.
    bool hasSpread = std::any_of(effectiveArgs.begin(), effectiveArgs.end(), [](const Expr& a) { return is<ExprSpread>(a); });
    int64_t paramCount = (int64_t)func->params.size();
    int64_t argCount = (int64_t)effectiveArgs.size();
    if (func->isVariadic) {
        // Variadic: min args = params - 1 (all but the variadic param).
        int64_t minArgs = paramCount - 1;
        for (int64_t i = 0; i < std::min(std::max<int64_t>(minArgs, 0), argCount); i++) {
            if (is<ExprSpread>(effectiveArgs[(size_t)i])) {
                errors.push_back("line " + str(expr.line) + ": spread cannot fill fixed parameters of variadic '" + expr.callee +
                                 "' yet; pass the fixed arguments separately");
                return IrType{};
            }
        }
        if (argCount < minArgs) {
            errors.push_back("line " + str(expr.line) + ": '" + expr.callee + "' expects at least " + str((long long)minArgs) + " args, got " +
                             str((long long)argCount));
            return IrType{};
        }
    } else if (hasSpread) {
        // A spread arg fills remaining params - skip the count check (runtime handles correctness).
    } else if (argCount > paramCount) {
        errors.push_back("line " + str(expr.line) + ": '" + expr.callee + "' expects " + str((long long)paramCount) + " args, got " +
                         str((long long)argCount));
        return IrType{};
    } else if (argCount < paramCount) {
        int64_t minArgs = paramCount - (int64_t)func->defaults.size();
        if (argCount < minArgs) {
            errors.push_back("line " + str(expr.line) + ": '" + expr.callee + "' expects at least " + str((long long)minArgs) + " args, got " +
                             str((long long)argCount));
            return IrType{};
        }
    }
    bool isGeneric = !func->typeParams.empty();
    // `put<Rect>(…)` states what `T` is, so every parameter written in terms of
    // `T` states its type too. Seeding an argument with that is what lets one
    // be written `.(…)`, and what lets a nested call whose own parameter is
    // `Store<T>` infer its argument in turn. Read from the declaration rather
    // than the symbol: a type parameter erases to `Any` in a resolved
    // signature, and what is needed here is the shape the author wrote.
    const FuncDecl* statedDecl = expr.typeArgs.empty() || func->typeParams.empty() ? nullptr : declaredFunction(expr.callee);
    // A hole is an argument the caller did not write, so it states nothing:
    // `add<Short, _, Long>(…)` pins two and leaves one to the argument at that
    // position.
    OrderedMap<std::string, TypeRef> stated;
    if (statedDecl) {
        for (size_t i = 0; i < func->typeParams.size() && i < expr.typeArgs.size(); i++) {
            if (!isHole(expr.typeArgs[i])) stated.set(func->typeParams[i], expr.typeArgs[i]);
        }
    }
    // `fin ratio: Double = same(0.1)` states `T` through the place the result lands in.
    OrderedMap<std::string, TypeRef> fromResult;
    if (isGeneric && expr.typeArgs.empty()) {
        if (const FuncDecl* decl = declaredFunction(expr.callee)) fromResult = literalBindingsFromResult(expr, *func, *decl, effectiveArgs);
    }
    if (!fromResult.empty()) {
        statedDecl = declaredFunction(expr.callee);
        for (const auto& [name, ref] : fromResult) stated.set(name, ref);
    }
    std::vector<IrType> argTypes;
    std::vector<CallBorrow> borrows;
    std::vector<ActiveBorrow> borrowedBefore = pendingBorrows;
    // Resolve a spread source once: its element type checks the arguments,
    // while its own array type determines cardinality.
    OrderedMap<int32_t, std::optional<int64_t>> spreadSizes;
    for (size_t i = 0; i < effectiveArgs.size(); i++) {
        const Expr& arg = effectiveArgs[i];
        IrType declaredType;
        if (i < func->params.size()) {
            declaredType = func->params[i].second;
        } else if (!func->params.empty()) {
            declaredType = func->params.back().second;
        } else {
            declaredType = IrTypes::any();
        }
        IrType written = declaredType;
        if (func->isVariadic && (int64_t)i >= paramCount - 1) {
            const IrTypeArray* array = irAs<IrTypeArray>(declaredType);
            written = array ? array->element : declaredType;
        }
        IrType paramType = written;
        if (statedDecl && i < statedDecl->params.size()) {
            paramType = IrTypes::resolve(arena, withStatedTypeArgs(statedDecl->params[i].type, stated));
        } else if (isGeneric && CollectionArguments::needsContext(*this, arg)) {
            if (const auto* decl = declaredFunction(expr.callee)) {
                OrderedSet<std::string> params;
                for (const auto& name : func->typeParams) params.add(name);
                auto pattern = [&](size_t j) {
                    return j < decl->params.size() && !decl->params[j].variadic ? decl->params[j].type : TypeRef{};
                };
                if (auto known = CollectionArguments::expected(*this, i, effectiveArgs, argTypes, params, pattern)) paramType = known;
            }
        } else if (isGeneric && i > 0 && takesItsTypeFromContext(arg)) {
            // `put(store, .(1, 2))` - the arguments before this one already say what `T` is.
            if (TypeRef known = parameterTypeAfter(*func, declaredFunction(expr.callee), i, argTypes)) paramType = IrTypes::resolve(arena, known);
        }
        IrType argType;
        if (const ExprSpread* spread = as<ExprSpread>(arg)) {
            const IrTypeArray* array = resolveSpreadArray(*spread);
            if (!array) return IrType{};
            spreadSizes.set((int32_t)i, knownSpreadSize(spread->array, *array));
            argType = array->element;
        } else {
            argType = selectedArgument && i == 0 ? selectedArgument : resolveContextualArgument(arg, paramType);
            if (!argType) return IrType{};
            recordInlineTarget(arg, paramType, "", expr.callee, func->name);
        }
        argTypes.push_back(argType);
        if (printCall) {
            std::optional<std::string> refusal = undisplayable(argType);
            if (!refusal) refusal = unshownParameter(arg);
            if (refusal) {
                errors.push_back("line " + str(expr.line) + ": cannot print " + *refusal);
                return IrType{};
            }
        }
        int32_t index = (int32_t)i;
        // `f(x)` where the parameter is `p!` borrows x exclusively, so the
        // callee may write through it - which a `val`/`fin` binding does not permit.
        if (borrowsParameter(*func, index)) {
            checkNotGivenToBorrow(arg, index, *func, expr.callee, expr.line);
        }
        if (func->exclusiveParams.contains(index)) {
            std::string name = i < func->paramNames.size() ? func->paramNames[i] : str((long long)i + 1);
            checkValueMutable(arg, expr.line, "borrow mutably for parameter '" + name + "'");
        } else if (!func->sharedParams.contains(index)) {
            checkLend(arg, index, *func, expr.callee, expr.line);
            if (!isLend(arg)) checkArgumentTransfer(arg, argType, *func, index, expr.line);
        }
        if (std::optional<CallBorrow> borrow = callBorrow(arg, index, *func)) borrows.push_back(*borrow);
        if (!isGeneric && !isCompatible(paramType, adoptLiteralType(effectiveArgs[i], argType, paramType))) {
            errors.push_back("line " + str(expr.line) + ": arg " + str((long long)i + 1) + " of '" + expr.callee + "': expected " + shown(paramType) +
                             ", got " + shown(argType) + conformanceNote(paramType, argType));
        }
    }
    checkCallBorrowsApart(borrows, expr.callee, expr.line, borrowedBefore);
    callChanges(borrows, expr.callee, expr.line);
    // A variadic parameter takes every argument past the others.
    std::vector<std::pair<int32_t, Expr>> passed;
    for (size_t i = 0; i < effectiveArgs.size(); i++) {
        size_t parameter = func->params.empty() ? i : std::min(i, func->params.size() - 1);
        passed.emplace_back((int32_t)parameter, effectiveArgs[i]);
    }
    rememberLenders(&expr, *func, passed);
    storedByCall(*func, passed, expr.line);
    if (func->isTask && !func->exclusiveParams.empty() && &expr != awaitedCall) {
        errors.push_back("line " + str(expr.line) + ": await '" + expr.callee +
                         "' directly so its exclusive borrow ends before the caller continues");
    }
    // Generic function: infer type params from args for a precise return type.
    if (isGeneric) {
        if (const FuncDecl* funcDecl = declaredFunction(expr.callee)) {
            if (std::optional<IrType> inferred = resolveGenericCall(expr, *func, *funcDecl, effectiveArgs, argTypes, spreadSizes, fromResult)) {
                return *inferred;
            }
        }
    }
    // A function that asks what its `Any` holds is told by the call, through a copy of it for what is given.
    if (!isGeneric && takesAny(func->name)) {
        if (const FuncDecl* funcDecl = declaredFunction(expr.callee)) rememberGenericCall(expr, *funcDecl, {}, effectiveArgs, argTypes);
    }
    // A task can outlive the call that lent a parameter, even when its
    // handle is discarded. Check the captures after resolving the body so
    // inferred captures and borrows held by copied closures are visible too.
    if (expr.callee == "async" && &expr != awaitedCall && !effectiveArgs.empty()) {
        for (const ClosureBorrow& borrow : escapingBorrows(effectiveArgs.front())) {
            if (!borrow.mode) continue;
            const ActiveBorrow* alias = borrowHeldBy(borrow.source);
            std::string source = alias ? alias->owner : borrow.source;
            if (!borrowedNames.contains(source)) continue;
            errors.push_back("line " + str(borrow.line) + ": a task cannot keep a borrow of parameter '" + source +
                             "' after the call ends; await the task directly or capture an independent value");
        }
    }
    if (expr.callee == "async") {
        const IrTypeFunction* thunk = argTypes.empty() ? nullptr : irAs<IrTypeFunction>(argTypes.front());
        return make(arena, IrTypeTask{thunk ? thunk->ret : IrTypes::any()});
    }
    if (func->isTask) return make(arena, IrTypeTask{func->returnType});
    return func->returnType;
}

/**
 * Generic calls: binds the type parameters and checks the call's bounds. A value is a `return` from the
 * branch (none inside it: a failure); none goes on to the ordinary result.
 */
std::optional<IrType> TypeResolver::resolveGenericCall(ExprCall& expr, const FunctionSymbol& func, const FuncDecl& funcDecl,
                                                       const std::vector<Expr>& effectiveArgs, const std::vector<IrType>& argTypes,
                                                       const OrderedMap<int32_t, std::optional<int64_t>>& spreadSizes,
                                                       const OrderedMap<std::string, TypeRef>& fromResult) {
    Bindings bindings;
    for (size_t index = 0; index < func.typeParams.size(); index++) {
        if (index < expr.typeArgs.size() && !isHole(expr.typeArgs[index])) bindings.set(func.typeParams[index], {expr.typeArgs[index]});
    }
    for (const auto& [name, ref] : fromResult) bindings.set(name, {ref});
    // A parameter written around a type parameter binds it from the argument's
    // matching part - `Box<T>` against a `Box<Int>` - and an argument whose
    // type the call itself states goes first, so `max(5, n)` with `n: Long`
    // reads `T` as `Long` rather than as the literal's default.
    OrderedSet<std::string> typeParamSet;
    for (const std::string& p : func.typeParams) typeParamSet.add(p);
    for (bool literalsToo : {false, true}) {
        for (size_t i = 0; i < funcDecl.params.size(); i++) {
            if (funcDecl.params[i].variadic || i >= argTypes.size()) continue;
            bool untyped = i < effectiveArgs.size() && isUntypedLiteral(effectiveArgs[i]);
            if (untyped != literalsToo) continue;
            unifyTypeArguments(funcDecl.params[i].type, argTypes[i], typeParamSet, bindings);
        }
    }
    for (size_t i = 0; i < funcDecl.params.size(); i++) {
        const TypeRef& paramRef = funcDecl.params[i].type;
        const TypeRefNamed* named = as<TypeRefNamed>(paramRef);
        const TypeRefArray* array = as<TypeRefArray>(paramRef);
        const TypeRefNamed* element = array ? as<TypeRefNamed>(array->element) : nullptr;
        bool elementIsParam = element && contains(func.typeParams, element->name);
        if (named && contains(func.typeParams, named->name) && i < argTypes.size()) {
            bindings.getOrPut(named->name, {typeRefOf(arena, argTypes[i])});
        } else if (funcDecl.params[i].variadic && array && !elementIsParam) {
            // `...entries: MapEntry<K, V>` binds through each entry.
            for (size_t j = i; j < argTypes.size(); j++) unifyTypeArguments(array->element, argTypes[j], typeParamSet, bindings);
        } else if (funcDecl.params[i].variadic && array && elementIsParam) {
            std::vector<IrType> variadicArgs(argTypes.begin() + (std::ptrdiff_t)std::min(i, argTypes.size()), argTypes.end());
            if (funcDecl.variadicParam == element->name) {
                // `func<...T>` preserves each argument type as a heterogeneous pack.
                std::vector<TypeRef> pack;
                for (const IrType& t : variadicArgs) pack.push_back(typeRefOf(arena, t));
                bindings.set(element->name, std::move(pack));
            } else if (!variadicArgs.empty()) {
                // `func<T>(...values: T)` is homogeneous: infer one T and reject
                // mixed arguments instead of leaving T unresolved.
                TypeRef explicitRef = singleOrNull(bindings.get(element->name));
                IrType inferred = explicitRef ? IrTypes::resolve(arena, explicitRef) : variadicArgs.front();
                for (const IrType& t : variadicArgs) {
                    if (!isCompatible(inferred, t)) {
                        errors.push_back("line " + str(expr.line) + ": variadic arguments for '" + expr.callee + "' must share a type, got " +
                                         toString(inferred) + " and " + toString(t));
                        return IrType{};
                    }
                }
                bindings.getOrPut(element->name, {typeRefOf(arena, inferred)});
            }
        }
    }
    // Each argument is checked as the call's bindings made its parameter, as a
    // plain function's is: `pow(1.5, power)` against `exp: Int` is refused for
    // a `Double` power, and `pow(2.0, 3)` reads its `3` at the width `exp`
    // states. A variadic parameter checks every argument it takes.
    for (size_t i = 0; i < funcDecl.params.size(); i++) {
        const Param& param = funcDecl.params[i];
        TypeRef written = param.type;
        if (param.variadic) {
            const TypeRefArray* array = as<TypeRefArray>(written);
            written = array ? array->element : TypeRef{};
        }
        if (!written || mentionsUnbound(written, typeParamSet, bindings)) continue;
        IrType expected = IrTypes::resolve(arena, substituteTypeParams(written, bindings));
        // Inside generic code a binding can itself be a type parameter, which
        // the argument holds erased: neither side names a type to compare yet.
        if (namesTypeParameter(expected)) continue;
        size_t last = param.variadic ? argTypes.size() : std::min(i + 1, argTypes.size());
        for (size_t at = i; at < last && at < effectiveArgs.size(); at++) {
            if (is<ExprSpread>(effectiveArgs[at]) || !argTypes[at]) continue;
            if (!isCompatible(expected, adoptLiteralType(effectiveArgs[at], argTypes[at], expected))) {
                errors.push_back("line " + str(expr.line) + ": arg " + str((long long)at + 1) + " of '" + expr.callee + "': expected " +
                                 shown(expected) + ", got " + shown(argTypes[at]));
            }
        }
    }
    // `wrap(4)` is `wrap<Int>(4)` from here on: lowering reads what was
    // inferred rather than inferring it again. Only a call that wrote no type
    // arguments, and only once every parameter is bound to a single type.
    std::vector<TypeRef> inferredArgs;
    bool allBound = true;
    for (const std::string& p : func.typeParams) {
        TypeRef single = singleOrNull(bindings.get(p));
        if (!single) allBound = false;
        inferredArgs.push_back(single);
    }
    if (!funcDecl.variadicParam) {
        if (allBound) rememberGenericCall(expr, funcDecl, inferredArgs, effectiveArgs, argTypes);
        else passOnTypes(funcDecl.name);
    }
    if (expr.typeArgs.empty() && !funcDecl.variadicParam && allBound) {
        expr.inferredTypeArgs = std::move(inferredArgs);
    } else {
        expr.inferredTypeArgs = std::nullopt;
    }
    checkCallConstraints(expr, func, bindings, funcDecl.variadicParam, argTypes, spreadSizes);
    // A call that wrote its type arguments is `BoundChecker`'s.
    if (expr.typeArgs.empty()) {
        std::vector<PassedArgument> passed;
        for (size_t i = 0; i < funcDecl.params.size(); i++) {
            if (funcDecl.params[i].variadic) continue;
            if (i >= effectiveArgs.size() || is<ExprSpread>(effectiveArgs[i])) continue;
            passed.push_back(PassedArgument{funcDecl.params[i].type, effectiveArgs[i], i < argTypes.size() ? argTypes[i] : IrType{}});
        }
        checkPassedOn(expr.callee, func.typeParams, func.whereClause, passed, concretelyBound(func.typeParams, bindings), expr.line, true);
    }
    if (func.returnTypeRef) {
        try {
            static const std::vector<TypeFunctionDecl> none;
            TypeRef resolved = TypeFunctionEvaluator::resolve(arena, func.returnTypeRef, program ? program->typeFunctions : none, bindings);
            const TypeRefNamed* named = as<TypeRefNamed>(resolved);
            if (!named || !TypeFunctionCall::isCall(*named)) return seenHere(IrTypes::resolve(arena, resolved));
        } catch (const CompileFailure& failure) {
            if (failure.kind != FailureKind::IllegalState) throw;
            errors.push_back("line " + str(expr.line) + ": " + failure.message);
            return IrType{};
        }
    }
    return std::nullopt;
}

/**
 * [type] as the code being checked holds a value of it: a type parameter of its own is an erased slot, by itself, in an
 * optional or as a part. A pack's argument keeps its name.
 */
IrType TypeResolver::seenHere(const IrType& type) {
    if (const IrTypeNamed* named = irAs<IrTypeNamed>(type)) {
        return named->args.empty() && currentFuncTypeParams.contains(named->name) ? IrTypes::any() : type;
    }
    if (const IrTypeNullable* optional = irAs<IrTypeNullable>(type)) {
        IrType inner = seenHere(optional->inner);
        return irEquals(inner, optional->inner) ? type : IrType(make(arena, IrTypeNullable{inner}));
    }
    if (const IrTypeArray* array = irAs<IrTypeArray>(type)) {
        IrType element = seenHere(array->element);
        return irEquals(element, array->element) ? type : IrType(make(arena, IrTypeArray{element, array->size}));
    }
    if (const IrTypeTuple* tuple = irAs<IrTypeTuple>(type)) {
        IrTypeTuple seen{{}, tuple->lent};
        for (const IrType& part : tuple->elements) seen.elements.push_back(seenHere(part));
        IrType out = make(arena, std::move(seen));
        return irEquals(out, type) ? type : out;
    }
    return type;
}

/**
 * The type parameters of a generic call that only literal arguments bind, read from the type the call's
 * result is asked to have: `fin ratio: Double = same(0.1)` is `same<Double>`, as `fin b: Long = 42` reads
 * `42` as a `Long`. A literal states no width of its own, so the place the result lands in does. Only a
 * numeric binding is taken (a nullable one for its inner type), and never one a written argument states.
 */
/** Whether [arg] leaves its type to its place: `.(1, 2)`, `.Red`, a choice or list of such, or a block, for its parameters'. */
bool TypeResolver::takesItsTypeFromContext(const Expr& arg) {
    switch (arg.kind()) {
        case ExprKind::InferredMember:
        case ExprKind::Lambda:
            return true;
        case ExprKind::Grouping: return takesItsTypeFromContext(cast<ExprGrouping>(arg).expr);
        case ExprKind::IfExpr: return takesItsTypeFromContext(cast<ExprIfExpr>(arg).thenExpr) || takesItsTypeFromContext(cast<ExprIfExpr>(arg).elseExpr);
        case ExprKind::ArrayLiteral: {
            const std::vector<Expr>& elements = cast<ExprArrayLiteral>(arg).elements;
            return !elements.empty() && takesItsTypeFromContext(elements.front());
        }
        default: return false;
    }
}

/**
 * The type of parameter [index] of the generic [func], declared as [decl], once the [earlier]
 * arguments have said what each of its type parameters is; none while one of them is still open.
 */
TypeRef TypeResolver::parameterTypeAfter(const FunctionSymbol& func, const FuncDecl* decl, size_t index, const std::vector<IrType>& earlier) {
    if (!decl || index >= decl->params.size() || decl->params[index].variadic) return TypeRef{};
    OrderedSet<std::string> params;
    for (const std::string& name : func.typeParams) params.add(name);
    Bindings found;
    for (size_t i = 0; i < index && i < earlier.size(); i++) unifyTypeArguments(decl->params[i].type, earlier[i], params, found);
    return boundParameterType(decl->params[index].type, params, found);
}

/**
 * [written], a parameter's type, for what [found] says of the type parameters [params]; none while one of them is still open.
 * What a function type answers may be: `(U) -> V` gives a closure its parameters, and the closure says what `V` is.
 */
TypeRef TypeResolver::boundParameterType(const TypeRef& written, const OrderedSet<std::string>& params, const Bindings& found) {
    OrderedMap<std::string, TypeRef> bound;
    for (const std::string& name : params) {
        if (TypeRef ref = singleOrNull(found.get(name))) bound.set(name, ref);
    }
    if (!mentionsUnbound(written, params, found)) return withStatedTypeArgs(written, bound);
    const TypeRefFunction* function = as<TypeRefFunction>(written);
    if (!function) return TypeRef{};
    auto open = [&](const TypeRef& ref) { return mentionsUnbound(ref, params, found); };
    if (std::any_of(function->params.begin(), function->params.end(), open)) return TypeRef{};
    if (std::any_of(function->receivers.begin(), function->receivers.end(), open)) return TypeRef{};
    TypeRefNamed any;
    any.name = "Any";
    for (const std::string& name : params) {
        if (!bound.contains(name)) bound.set(name, make(arena, TypeRefNamed(any)));
    }
    return withStatedTypeArgs(written, bound);
}

OrderedMap<std::string, TypeRef> TypeResolver::literalBindingsFromResult(const ExprCall& expr, const FunctionSymbol& func, const FuncDecl& decl,
                                                                         const std::vector<Expr>& args) {
    OrderedMap<std::string, TypeRef> bound;
    auto expected = expectedCallResults.find(&expr);
    if (expected == expectedCallResults.end() || !expected->second || !func.returnTypeRef || decl.variadicParam) return bound;
    OrderedSet<std::string> literalOnly;
    OrderedSet<std::string> written;
    static const Bindings none;
    for (size_t i = 0; i < decl.params.size() && i < args.size(); i++) {
        if (decl.params[i].variadic || is<ExprSpread>(args[i])) return bound;
        bool literal = isUntypedLiteral(args[i]);
        for (const std::string& name : func.typeParams) {
            if (!mentionsUnbound(decl.params[i].type, OrderedSet<std::string>{name}, none)) continue;
            if (literal) literalOnly.add(name);
            else written.add(name);
        }
    }
    if (literalOnly.empty()) return bound;
    OrderedSet<std::string> params;
    for (const std::string& name : func.typeParams) params.add(name);
    Bindings fromResult;
    unifyTypeArguments(func.returnTypeRef, expected->second, params, fromResult);
    for (const std::string& name : literalOnly) {
        if (written.contains(name)) continue;
        TypeRef ref = singleOrNull(fromResult.get(name));
        if (!ref) continue;
        IrType type = IrTypes::resolve(arena, ref);
        if (const IrTypeNullable* nullable = irAs<IrTypeNullable>(type)) type = nullable->inner;
        if (!IrTypes::isNumeric(type)) continue;
        bound.set(name, typeRefOf(arena, type));
    }
    return bound;
}

}  // namespace azora
