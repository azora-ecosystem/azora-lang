// IrGenerator: lowerExpr's `is Expr.Call` branch - builtin
// aggregates, literals at a width, value calls, constructions (unions, ctors,
// fields), function calls with named, default, variadic and spread arguments.
#include "ir/ir_generator.h"

#include <algorithm>

#include "base/failure.h"
#include "base/text.h"
#include "frontend/ast_util.h"
#include "ir/mangling.h"
#include "semantic/member_types.h"
#include "semantic/type_function_evaluator.h"

namespace azora {

namespace {

[[noreturn]] void indexOutOfBounds(int64_t index, size_t length) {
    failWith(FailureKind::IndexOutOfBounds, "Index " + std::to_string(index) + " out of bounds for length " + std::to_string(length));
}

}  // namespace

IrExpr IrGenerator::lowerCall(const ExprCall& expr) {
    if (expr.typedCopy) {
        ExprCall typed = expr;
        typed.callee = *expr.typedCopy;
        typed.typedCopy = std::nullopt;
        typed.typeArgs.clear();
        typed.inferredTypeArgs = std::nullopt;
        return lowerCall(typed);
    }
    if (std::optional<std::vector<Expr>> marked = copiedArguments(expr.args)) {
        ExprCall copying = expr;
        copying.args = std::move(*marked);
        return lowerCall(copying);
    }
    if (expr.callee == "__step_stuck_text" && !expr.receiver) {
        if (expr.args.size() != 1) failArgument(expr.args.empty() ? "List is empty." : "List has more than one element.");
        return stepStuckText(expr.args[0]);
    }
    // `Array(a, b, c)` - the compiler's own aggregate.
    if (expr.callee == Intrinsics::ARRAY && !expr.receiver) return lowerExpr(arrayCallLiteral(arena, expr));
    if (expr.callee == Intrinsics::TUPLE && !expr.receiver) {
        if (ExprTupleLit* tuple = tupleCallLiteral(arena, expr)) {
            const std::vector<TypeRef>& parts = expr.inferredTypeArgs ? *expr.inferredTypeArgs : expr.typeArgs;
            if (!parts.empty()) tuple->contextualType = make(arena, TypeRefTuple{parts});
            return lowerExpr(tuple);
        }
    }
    // `Byte(4)` - a literal read at a width: no call is made at all.
    if (IrExpr literal = literalAtWidth(expr)) return literal;
    // `Float4(1.0, 2.0, 3.0, 4.0)` - a SIMD vector built from its lanes.
    if (IrType vector = vectorCallee(expr)) return lowerVectorConstruction(expr, vector);
    // Value call `receiver(args)` - an indirect call carrying the function value.
    if (expr.receiver) {
        IrExpr target = lowerExpr(expr.receiver);
        const IrTypeFunction* callable = irAs<IrTypeFunction>(typeOf(target));
        IrType ret = callable ? callable->ret : IrTypes::any();
        std::vector<IrExpr> args;
        for (const Expr& a : expr.args) args.push_back(lowerExpr(a));
        if (callable) {
            for (const IrExpr& c : contextualArguments(*callable, (int32_t)expr.args.size())) args.push_back(c);
        }
        return call("", std::move(args), ret, target);
    }
    if (expr.callee == "__defaultLogLevel") {
        const std::vector<std::string>* levels = table.lookupEnum("LogLevel");
        if (!levels || levels->empty()) fail("LogLevel must declare at least one variant");
        return irEnumLiteral(arena, "LogLevel", levels->front());
    }
    // Resolve import aliases; `Self(…)` inside an impl builds the type the impl is on.
    std::string calleeName = expr.callee == "Self" && currentReceiverType ? *currentReceiverType : expr.callee;
    const std::string* aliasedCallee = table.aliasMap.get(calleeName);
    std::string actualCallee = aliasedCallee ? *aliasedCallee : calleeName;
    // A pack and a member may share a name, and inside `with` the member is what was meant.
    if (IrExpr contextual = contextualCall(expr)) return contextual;
    const StructType* structType = table.lookupStruct(actualCallee);
    if (!structType) structType = table.lookupStruct(calleeName);
    // What the construction wrote, or what the resolver inferred when it wrote nothing: `Box(7)` is a `Box<Int>`.
    const std::vector<TypeRef>& statedTypeArgs = expr.typeArgs.empty() && expr.inferredTypeArgs ? *expr.inferredTypeArgs : expr.typeArgs;
    auto resolvedTypeArgs = [&] {
        std::vector<IrType> out;
        for (const TypeRef& t : statedTypeArgs) out.push_back(resolveType(t, currentGenericTypeParams));
        return out;
    };
    auto namedType = [&](const std::string& name, std::vector<IrType> args) -> IrType {
        IrTypeNamed n;
        n.name = name;
        n.args = std::move(args);
        return make(arena, std::move(n));
    };
    if (structType && structType->isUnion) {
        // `Value(f: 1.5)` - exactly one member is named, and it initializes the shared slot.
        const ExprNamedArg* namedArg = nullptr;
        for (const Expr& a : expr.args) {
            if ((namedArg = as<ExprNamedArg>(a))) break;
        }
        const StructField* member = nullptr;
        if (namedArg) {
            for (const StructField& f : structType->fields) {
                if (f.name == namedArg->name) {
                    member = &f;
                    break;
                }
            }
            if (!member) failWith(FailureKind::NoSuchElement, "Collection contains no element matching the predicate.");
        } else {
            if (structType->fields.empty()) failWith(FailureKind::NoSuchElement, "List is empty.");
            member = &structType->fields.front();
        }
        Expr value = namedArg ? namedArg->value : (expr.args.empty() ? Expr{} : expr.args.front());
        IrExpr lowered = coerceToFloat(lowerExpr(value ? value : Expr(make(arena, ExprNullLiteral{}))), member->type);
        return make(arena, IrExprStructCtor{actualCallee, {member->name}, {lowered}, named(actualCallee)});
    }
    if (structType) {
        std::vector<std::string> fieldNames;
        for (const StructField& f : structType->fields) fieldNames.push_back(f.name);
        // Named arguments are reordered to field order first; a positional list already is one.
        bool anyNamed = false;
        for (const Expr& a : expr.args) anyNamed = anyNamed || is<ExprNamedArg>(a);
        std::vector<Expr> supplied = anyNamed ? mapNamedArguments(expr.args, fieldNames) : expr.args;
        std::vector<TypeRef> built =
            constructionArgs(actualCallee, expr.typeArgs, expr.inferredTypeArgs ? expr.inferredTypeArgs : builtTypeArgs(actualCallee, fieldNames, supplied));
        OrderedMap<std::string, IrExpr> drops = packDrops(actualCallee, built);
        std::vector<IrExpr> args =
            withDescriptors(actualCallee, fieldNames, loweredFieldValues(*structType, supplied, built, resolvedTypeArgs(), drops), expr.typeArgs, expr.line,
                            expr.inferredTypeArgs);
        // Only the built value carries the drop fields: they follow what the call wrote.
        std::vector<std::string> builtNames = fieldNames;
        std::vector<IrExpr> builtArgs = args;
        appendDrops(drops, builtNames, builtArgs);
        // `ctor .()` is the constructor of a call that writes no arguments: build, then run the ctor on it.
        std::optional<std::string> zeroCtor = expr.args.empty() ? receiverOnlyCtorSymbol(actualCallee, table) : std::nullopt;
        if (zeroCtor) {
            IrExpr built = make(arena, IrExprStructCtor{actualCallee, builtNames, builtArgs, namedType(actualCallee, resolvedTypeArgs())});
            const FunctionSymbol* f = table.lookupFunction(*zeroCtor);
            if (!f) failWith(FailureKind::NullPointer, "");
            IrType ctorReturn = f->returnType;
            return call(ctorRunSymbol(actualCallee), {built}, irIs<IrTypeUnit>(ctorReturn) ? typeOf(built) : ctorReturn);
        }
        // A declared `ctor` of the same arity takes precedence over filling fields positionally.
        const FunctionSymbol* probeCtor = nullptr;
        for (size_t arity = expr.args.size(); arity <= expr.args.size() + 8 && !probeCtor; arity++) {
            probeCtor = table.lookupFunction(ctorFactoryName(actualCallee, (int32_t)arity));
        }
        // A variadic ctor answers a call wider than its own arity.
        for (size_t arity = expr.args.size(); arity >= 1 && !probeCtor; arity--) {
            const FunctionSymbol* f = table.lookupFunction(ctorFactoryName(actualCallee, (int32_t)arity));
            if (f && f->isVariadic) probeCtor = f;
        }
        const FunctionSymbol* declaredCtor = nullptr;
        if (probeCtor) {
            declaredCtor = table.lookupFunction(ctorFactoryName(actualCallee, (int32_t)probeCtor->paramNames.size() - probeCtor->contextualParams));
            if (!declaredCtor) declaredCtor = probeCtor;
        }
        IrTypeNamed owner;
        owner.name = actualCallee;
        owner.args = resolvedTypeArgs();
        for (const TypeRef& t : expr.typeArgs) {
            const TypeRefConst* c = as<TypeRefConst>(t);
            owner.constArgs.push_back(c ? std::optional<int64_t>(c->value) : std::nullopt);
        }
        std::optional<FunctionSymbol> typedCtor;
        if (declaredCtor) typedCtor = instantiateMember(arena, table, owner, *declaredCtor);
        // What the ctor's own bounds on the type's parameters are described
        // with: read off the arguments the construction wrote or was inferred to have.
        TypeRefNamed writtenOwner;
        writtenOwner.name = actualCallee;
        writtenOwner.args = statedTypeArgs;
        auto ctorDescriptors = [&](const std::string& factory) {
            return memberDescriptorArgs(owner, factory, statedTypeArgs.empty() ? nullptr : &writtenOwner, expr.line);
        };
        // A bounded pack's descriptors come from the type arguments this call names.
        std::vector<IrExpr> builtSelf;
        if (typedCtor) {
            if (IrExpr self = boundedSelf(actualCallee, expr.typeArgs, expr.line, expr.inferredTypeArgs)) builtSelf.push_back(self);
        }
        if (typedCtor) {
            const FunctionSymbol& physicalCtor = *declaredCtor;
            const FunctionSymbol& ctor = *typedCtor;
            // A ctor that names receivers beyond its own takes them from the scope the call sits in.
            std::vector<IrExpr> scopeArgs;
            bool allInScope = true;
            for (size_t i = 0; i < ctor.params.size() && i < (size_t)ctor.contextualParams; i++) {
                IrExpr v = contextualValueOf(ctor.params[i].second);
                allInScope = allInScope && (bool)v;
                scopeArgs.push_back(v);
            }
            if (allInScope) {
                // Named and positional arguments bind as at any other call; a gap takes the ctor's default.
                std::vector<std::string> written;
                for (size_t i = (size_t)std::min<int64_t>(ctor.contextualParams, (int64_t)ctor.paramNames.size()); i < ctor.paramNames.size(); i++) {
                    written.push_back(ctor.paramNames[i]);
                }
                std::vector<Expr> slots(std::max(written.size(), expr.args.size()));
                std::vector<Expr> ctorArgs = expr.args;
                int64_t trailing = (int64_t)written.size() - 1;
                if (!ctorArgs.empty() && is<ExprLambda>(ctorArgs.back()) && trailing >= 0) {
                    size_t at = (size_t)ctor.contextualParams + (size_t)trailing;
                    if (at < ctor.params.size() && irIs<IrTypeFunction>(ctor.params[at].second)) {
                        slots[(size_t)trailing] = ctorArgs.back();
                        ctorArgs.pop_back();
                    }
                }
                for (const Expr& argument : ctorArgs) {
                    const ExprNamedArg* n = as<ExprNamedArg>(argument);
                    if (!n) continue;
                    int64_t index = -1;
                    for (size_t i = 0; i < written.size(); i++) {
                        if (written[i] == n->name) {
                            index = (int64_t)i;
                            break;
                        }
                    }
                    if (index < 0 || (size_t)index >= slots.size()) indexOutOfBounds(index, slots.size());
                    slots[(size_t)index] = n->value;
                }
                size_t next = 0;
                for (const Expr& argument : ctorArgs) {
                    if (is<ExprNamedArg>(argument)) continue;
                    while (next < slots.size() && slots[next]) next++;
                    if (next >= slots.size()) indexOutOfBounds((int64_t)next, slots.size());
                    slots[next] = argument;
                }
                std::vector<IrExpr> callArgs = builtSelf;
                for (const IrExpr& s : scopeArgs) callArgs.push_back(s);
                auto argument = [&](const Expr& value, bool left, size_t parameter) {
                    TypeRef declared = parameter < physicalCtor.paramTypeRefs.size() ? physicalCtor.paramTypeRefs[parameter] : TypeRef{};
                    if (!left) return expecting(builtWith(actualCallee, built, declared), [&] { return lowerExpr(value); });
                    // `value: T = .()` builds whatever type this construction gives `T`.
                    const ExprInferredMember* made = as<ExprInferredMember>(value);
                    const TypeRefNamed* parameterType = as<TypeRefNamed>(declared);
                    if (made && made->name.empty() && made->ctorArgs && parameterType &&
                        std::find(structType->typeParams.begin(), structType->typeParams.end(), parameterType->name) != structType->typeParams.end()) {
                        if (const IrTypeNamed* given = irAs<IrTypeNamed>(ctor.params.at(parameter).second)) {
                            ExprCall construction;
                            construction.callee = given->name;
                            construction.args = *made->ctorArgs;
                            for (const IrType& type : given->args) construction.typeArgs.push_back(typeRefOf(arena, type));
                            construction.line = expr.line;
                            construction.column = expr.column;
                            return lowerExpr(make(arena, std::move(construction)));
                        }
                    }
                    return defaulting(declared, drops, [&] { return lowerExpr(value); });
                };
                // `.(1, 2, 3)` into `ctor .(...args: T)`: the fixed parameters take theirs, the rest one array.
                if (ctor.isVariadic) {
                    size_t fixedCount = written.size() - 1;
                    for (size_t i = 0; i < fixedCount && i < slots.size(); i++) {
                        size_t parameterIndex = (size_t)ctor.contextualParams + i;
                        const IrType& slot = ctor.params.at(parameterIndex).second;
                        Expr value = slots[i];
                        if (!value) {
                            if (const Expr* d = ctor.defaults.get((int32_t)parameterIndex)) value = *d;
                        }
                        if (!value) fail("'" + actualCallee + "' has no value for a fixed parameter");
                        callArgs.push_back(coerceToFloat(argument(value, !slots[i], parameterIndex), slot));
                    }
                    const IrType& logicalElement = irCast<IrTypeArray>(ctor.params.back().second).element;
                    std::vector<IrExpr> rest;
                    for (size_t i = fixedCount; i < slots.size(); i++) {
                        if (slots[i]) rest.push_back(coerceToFloat(lowerExpr(slots[i]), logicalElement));
                    }
                    // Pack the callee's physical slots: a generic ctor reads erased elements.
                    const IrType& element = irCast<IrTypeArray>(physicalCtor.params.back().second).element;
                    // `Type(...items)` handing on an array already laid out as the callee's slots passes that array.
                    IrExpr whole;
                    if (rest.size() == 1) {
                        if (const IrExprSpread* spread = as<IrExprSpread>(rest[0])) {
                            const IrTypeArray* a = irAs<IrTypeArray>(typeOf(spread->array));
                            if (a && irEquals(a->element, element)) whole = spread->array;
                        }
                    }
                    if (whole) {
                        callArgs.push_back(whole);
                    } else {
                        std::vector<IrExpr> slotted;
                        for (const IrExpr& r : rest) slotted.push_back(seenAsBound(tupleAtSlot(r, element, logicalElement), element, logicalElement));
                        int64_t count = (int64_t)rest.size();
                        callArgs.push_back(make(arena, IrExprArrayLiteral{std::move(slotted), make(arena, IrTypeArray{element, count})}));
                    }
                    for (const IrExpr& d : ctorDescriptors(ctor.name)) callArgs.push_back(d);
                    return call(ctor.name, std::move(callArgs), ctor.returnType);
                }
                for (size_t i = 0; i < written.size() && i < slots.size(); i++) {
                    size_t parameterIndex = (size_t)ctor.contextualParams + i;
                    IrType slot = parameterIndex < ctor.params.size() ? ctor.params[parameterIndex].second : IrType{};
                    Expr value = slots[i];
                    if (!value) {
                        if (const Expr* d = ctor.defaults.get((int32_t)parameterIndex)) value = *d;
                    }
                    if (!value) fail("'" + actualCallee + "' has no value for '" + written[i] + "'");
                    IrExpr lowered = argument(value, !slots[i], parameterIndex);
                    if (slot) lowered = coerceToFloat(lowered, slot);
                    if (slot && parameterIndex < physicalCtor.params.size()) lowered = seenAsBound(lowered, physicalCtor.params[parameterIndex].second, slot);
                    callArgs.push_back(lowered);
                }
                for (const IrExpr& d : ctorDescriptors(ctor.name)) callArgs.push_back(d);
                return call(ctor.name, std::move(callArgs), ctor.returnType);
            }
        }
        // Keep the explicit type arguments (`Box<Double>(…)`) on the result type.
        return make(arena, IrExprStructCtor{actualCallee, builtNames, builtArgs, namedType(actualCallee, resolvedTypeArgs())});
    }
    if (const FunctionSymbol* func = table.lookupFunction(expr.callee)) {
        // Lower args, flattening any Spread expressions.
        std::vector<IrExpr> loweredArgs;
        for (size_t i = 0; i < expr.args.size(); i++) {
            const Expr& arg = expr.args[i];
            if (const ExprSpread* s = as<ExprSpread>(arg)) loweredArgs.push_back(make(arena, IrExprSpread{lowerExpr(s->array)}));
            else loweredArgs.push_back(expecting(expectedArgument(*func, expr, i), [&] { return lowerExpr(arg); }));
        }
        // Named arguments are reordered to parameter order (pre-spread only).
        std::vector<Expr> callArgs = func->isVariadic ? expr.args : bindTrailingLambda(expr.args, func->params, 0);
        bool anyNamed = false, anySpread = false;
        for (const Expr& a : callArgs) {
            anyNamed = anyNamed || is<ExprNamedArg>(a);
            anySpread = anySpread || is<ExprSpread>(a);
        }
        std::vector<IrExpr> args;
        // A default value the call leaves to [func] names [func]'s type parameters: what this call gives them.
        auto defaultDrops = [&] {
            OrderedMap<std::string, IrExpr> drops;
            auto dropped = functionDropParams.find(func->name);
            if (dropped == functionDropParams.end()) return drops;
            std::vector<IrExpr> given = dropArgs(func->name, expr, func->typeParams, args);
            for (size_t i = 0; i < given.size(); i++) drops.set(dropped->second[i], given[i]);
            return drops;
        };
        if (anyNamed && !func->paramNames.empty()) {
            std::vector<Expr> slots = mapNamedArguments(callArgs, func->paramNames);
            if (func->isVariadic || anySpread) {
                for (size_t i = 0; i < func->paramNames.size(); i++) {
                    if (slots[i]) args.push_back(lowerExpr(slots[i]));
                }
            } else {
                // A named argument can leave an earlier parameter unfilled: that gap is its default.
                args = fillArgumentGaps(slots, *func, expr.callee, defaultDrops);
            }
        } else {
            args = loweredArgs;
        }
        const FuncDecl* funcDecl = nullptr;
        if (auto it = functionDecls.find(func->name); it != functionDecls.end()) funcDecl = it->second;
        else if (auto it2 = functionDecls.find(expr.callee); it2 != functionDecls.end()) funcDecl = it2->second;
        IrType homogeneousVariadicType;
        if (funcDecl && !funcDecl->variadicParam && !funcDecl->params.empty() && funcDecl->params.back().variadic) {
            const TypeRefArray* array = as<TypeRefArray>(funcDecl->params.back().type);
            const TypeRefNamed* element = array ? as<TypeRefNamed>(array->element) : nullptr;
            int64_t typeParamIndex = -1;
            if (element) {
                for (size_t i = 0; i < func->typeParams.size(); i++) {
                    if (func->typeParams[i] == element->name) {
                        typeParamIndex = (int64_t)i;
                        break;
                    }
                }
            }
            if (typeParamIndex >= 0) {
                if ((size_t)typeParamIndex < expr.typeArgs.size() && !isHole(expr.typeArgs[(size_t)typeParamIndex])) {
                    homogeneousVariadicType = resolveType(expr.typeArgs[(size_t)typeParamIndex]);
                }
                if (!homogeneousVariadicType && func->params.size() >= 1 && func->params.size() - 1 < args.size()) {
                    homogeneousVariadicType = typeOf(args[func->params.size() - 1]);
                }
            }
        }
        // Variadic: pack extra args into an array for the last param.
        bool hasSpread = false;
        for (const IrExpr& a : args) hasSpread = hasSpread || is<IrExprSpread>(a);
        std::vector<IrExpr> effectiveArgs;
        if (func->isVariadic && !func->params.empty() && args.size() >= func->params.size() - 1) {
            size_t fixedCount = func->params.size() - 1;
            effectiveArgs.assign(args.begin(), args.begin() + (std::ptrdiff_t)fixedCount);
            // Pack physical slots, even when inference knows the logical T.
            IrType elemType;
            if (const IrTypeArray* a = irAs<IrTypeArray>(func->params.back().second)) elemType = a->element;
            if (!elemType) elemType = homogeneousVariadicType;
            if (!elemType) elemType = IrTypes::any();
            std::vector<IrExpr> rest;
            for (size_t i = fixedCount; i < args.size(); i++) {
                IrExpr element = tupleAtSlot(args[i], elemType, homogeneousVariadicType);
                rest.push_back(homogeneousVariadicType ? seenAsBound(element, elemType, homogeneousVariadicType) : element);
            }
            std::optional<int64_t> restSize = hasSpread ? std::nullopt : std::optional<int64_t>((int64_t)(args.size() - fixedCount));
            effectiveArgs.push_back(make(arena, IrExprArrayLiteral{std::move(rest), make(arena, IrTypeArray{elemType, restSize})}));
        } else if (hasSpread) {
            // Non-variadic with spread: keep spread args for evalCall to splice.
            effectiveArgs = args;
        } else if (args.size() < func->params.size() && !func->defaults.empty()) {
            effectiveArgs = args;
            for (size_t i = args.size(); i < func->params.size(); i++) {
                // The declaration in the current AST is the folded one, and is the authority here.
                Expr defaultValue;
                if (auto it = functionDecls.find(expr.callee); it != functionDecls.end() && i < it->second->params.size()) {
                    defaultValue = it->second->params[i].defaultValue;
                }
                if (!defaultValue) {
                    if (const Expr* d = func->defaults.get((int32_t)i)) defaultValue = *d;
                }
                if (!defaultValue) fail("Missing arg " + func->params[i].first + " of '" + expr.callee + "'");
                effectiveArgs.push_back(lowerDefaultArgument(defaultValue, *func, i, defaultDrops()));
            }
        } else {
            effectiveArgs = args;
        }
        // What the call wrote, or what the resolver inferred when it wrote nothing.
        std::vector<TypeRef> typeArgs = expr.typeArgs;
        if (typeArgs.empty() && expr.inferredTypeArgs) typeArgs = *expr.inferredTypeArgs;
        IrType callType;
        bool anyHole = false, mentionsAny = false;
        for (const TypeRef& t : typeArgs) {
            anyHole = anyHole || isHole(t);
            mentionsAny = mentionsAny || typeRefMentionsAny(t, currentGenericTypeParams);
        }
        bool stated = funcDecl && !typeArgs.empty() && !anyHole && !mentionsAny;
        OrderedMap<std::string, std::vector<TypeRef>> substitutions;
        if (stated) {
            for (size_t i = 0; i < func->typeParams.size() && i < typeArgs.size(); i++) substitutions.set(func->typeParams[i], {typeArgs[i]});
        }
        if (expr.callee == "async") {
            const IrTypeFunction* f = effectiveArgs.empty() ? nullptr : irAs<IrTypeFunction>(typeOf(effectiveArgs.front()));
            callType = make(arena, IrTypeTask{f ? f->ret : IrTypes::any()});
        } else if (func->isTask) {
            callType = make(arena, IrTypeTask{func->returnType});
        } else if (homogeneousVariadicType && irIs<IrTypeArray>(func->returnType)) {
            callType = make(arena, IrTypeArray{homogeneousVariadicType, std::nullopt});
        } else if (stated) {
            // A hole was never a type argument: the return type follows only when every one was said.
            TypeRef returnRef = funcDecl->returnType.ref;
            callType = returnRef ? resolveType(TypeFunctionEvaluator::resolve(arena, returnRef, typeFunctions, substitutions)) : func->returnType;
        } else {
            callType = func->returnType;
        }
        std::vector<IrExpr> displayArgs;
        if (func->isBridge && !func->isForeign &&
            (symbolDenotes(func->name, Intrinsics::PRINTLN) || symbolDenotes(func->name, Intrinsics::PRINT))) {
            // What is printed is what `"${value}"` would read.
            for (const IrExpr& a : effectiveArgs) displayArgs.push_back(rendered(a));
        } else {
            // An integer literal passed where a float is declared becomes one here, and so does one
            // passed where a type parameter the call binds to a number is: `same<Double>(1.0 / 3.0)`
            // divides Doubles.
            for (size_t i = 0; i < effectiveArgs.size(); i++) {
                if (i >= func->params.size()) {
                    displayArgs.push_back(effectiveArgs[i]);
                    continue;
                }
                IrType slot = func->params[i].second;
                IrType width = slot;
                IrType bound;
                if (stated && i < funcDecl->params.size() && !funcDecl->params[i].variadic) {
                    bound = resolveType(TypeFunctionEvaluator::resolve(arena, funcDecl->params[i].type, typeFunctions, substitutions));
                    if (IrTypes::isNumeric(bound)) width = bound;
                }
                IrExpr argument = coerceToFloat(tupleAtSlot(effectiveArgs[i], slot, bound), width);
                displayArgs.push_back(bound ? seenAsBound(argument, slot, bound) : argument);
            }
        }
        // A bounded type parameter's descriptor follows the written arguments.
        for (const IrExpr& d : descriptorArgs(func->name, expr, funcDecl ? funcDecl->typeParams : func->typeParams, args)) displayArgs.push_back(d);
        // And each type parameter's drop descriptor follows those.
        for (const IrExpr& d : dropArgs(func->name, expr, funcDecl ? funcDecl->typeParams : func->typeParams, args)) displayArgs.push_back(d);
        return call(func->name, std::move(displayArgs), callType);
    }
    // Calling a lambda stored in a variable.
    const VariableSymbol* v = table.lookupVariable(expr.callee);
    // A function value whose type erased to `Any`: an indirect call by variable name.
    if (v && !irIs<IrTypeFunction>(v->type) && irIs<IrTypeAny>(v->type)) {
        std::vector<IrExpr> args;
        for (const Expr& a : expr.args) args.push_back(lowerExpr(a));
        return call(resolveName(expr.callee), std::move(args), IrTypes::any());
    }
    if (v && irIs<IrTypeFunction>(v->type)) {
        const IrTypeFunction& fn = irCast<IrTypeFunction>(v->type);
        std::vector<IrExpr> args;
        if (fn.variadic) {
            // Variadic lambda (`<...T>{ … }`): pack all args into the single `it` array.
            std::vector<IrExpr> elems;
            for (const Expr& a : expr.args) elems.push_back(lowerExpr(a));
            IrType elemType = elems.empty() ? IrTypes::any() : typeOf(elems.front());
            args.push_back(make(arena, IrExprArrayLiteral{std::move(elems), make(arena, IrTypeArray{elemType, std::nullopt})}));
        } else {
            // The lambda states its parameter widths, so a literal written at the call takes them.
            for (size_t i = 0; i < expr.args.size(); i++) {
                if (i < fn.params.size()) args.push_back(coerceToFloat(lowerExpr(expr.args[i]), fn.params[i]));
                else args.push_back(lowerExpr(expr.args[i]));
            }
            for (const IrExpr& c : contextualArguments(fn, (int32_t)expr.args.size())) args.push_back(c);
        }
        return call("", std::move(args), fn.ret, var(resolveName(expr.callee), v->type));
    }
    // Compiler builtin: `convert::toString(x)` stringifies any value; the source's name is kept.
    if (symbolDenotes(expr.callee, Intrinsics::TO_STRING)) {
        std::vector<IrExpr> args;
        for (const Expr& a : expr.args) args.push_back(rendered(lowerExpr(a)));
        return call(expr.callee, std::move(args), IrTypes::string());
    }
    fail("undefined function or variable '" + expr.callee + "'");
}

}  // namespace azora
