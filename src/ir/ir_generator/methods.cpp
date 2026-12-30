// IrGenerator: impl members, lowerBody and its pending writes,
// the ownership of bindings, compound operators, indexed walks, narrowing.
#include "ir/ir_generator.h"

#include "base/failure.h"
#include "base/text.h"
#include "ir/mangling.h"
#include "semantic/comparison_dispatch.h"
#include "semantic/member_types.h"
#include "semantic/optional_narrowing.h"
#include "semantic/program_passes.h"

namespace azora {

/** Lowers an impl method into a free function `Type_method(self, ...)`. */
IrFunction IrGenerator::lowerMethod(const std::string& typeName, const FuncDecl& method) {
    struct Restore {
        IrGenerator& self;
        std::optional<std::string> nodeType;
        std::optional<std::string> memberName;
        ~Restore() {
            self.currentNodeType = nodeType;
            self.currentMemberName = memberName;
        }
    } restore{*this, currentNodeType, currentMemberName};
    currentNodeType = typeName;
    currentMemberName = method.writtenName();
    return lowerMethodInternal(typeName, method);
}

IrFunction IrGenerator::lowerMethodInternal(const std::string& typeName, const FuncDecl& method) {
    std::string mangled = memberSymbol(typeName, method, ctorOverloadedTypes.contains(typeName));
    const FunctionSymbol* symbol = table.lookupFunction(mangled);
    if (!symbol) failWith(FailureKind::NullPointer, "");
    std::optional<std::string> previousOwner = currentTraceOwner;
    currentTraceOwner = mangled;
    knownEnumValues.clear();
    OrderedSet<std::string> savedLocalNames = localNames;
    localNames = {};
    table.pushScope();
    pushNameScope();
    OrderedSet<std::string> savedReactiveNames = reactiveNames;
    OrderedMap<std::string, OrderedSet<std::string>> savedLazyDependencies = lazyReactiveDependencies;
    reactiveNames.clear();
    lazyReactiveDependencies.clear();
    std::vector<IrParam> mangledParams;
    for (const auto& [name, type] : symbol->params) {
        std::string m = registerName(name);
        VariableSymbol v;
        v.name = name;
        v.type = type;
        v.mutable_ = name != method.receiverName || method.receiverModifier != ParamModifier::SHARED;
        table.defineVariable(v);
        mangledParams.emplace_back(m, type);
    }
    std::vector<IrParam> memberWitnessParams;
    bool unnamedReceiverTuple = method.contextualParams > 0 && method.receiverName == "__receiver0";
    size_t receiverCount = std::min(symbol->params.size(), (size_t)(1 + method.contextualParams));
    IrType receiverTupleType;
    if (unnamedReceiverTuple) {
        IrTypeTuple tuple;
        for (size_t i = 0; i < receiverCount; i++) tuple.elements.push_back(symbol->params[i].second);
        receiverTupleType = make(arena, std::move(tuple));
    }
    std::vector<IrStmt> receiverTuplePrelude;
    if (receiverTupleType) {
        std::string selfName = registerName("self");
        VariableSymbol v;
        v.name = "self";
        v.type = receiverTupleType;
        v.mutable_ = false;
        table.defineVariable(v);
        std::vector<IrExpr> elements;
        for (size_t i = 0; i < receiverCount; i++) elements.push_back(var(resolveName(symbol->params[i].first), symbol->params[i].second));
        receiverTuplePrelude.push_back(make(arena, IrStmtFinDecl{selfName, receiverTupleType, make(arena, IrExprTupleLit{elements, receiverTupleType})}));
    }
    ContextFrame frame;
    IrType receiverType = symbol->params.empty() || method.receiverArgs.empty() ? named(typeName) : symbol->params[0].second;
    frame.values.push_back(receiverTupleType ? var(resolveName("self"), receiverTupleType) : var(resolveName(method.receiverName), receiverType));
    for (size_t i = 1; i < symbol->params.size() && i <= (size_t)method.contextualParams; i++) {
        frame.values.push_back(var(resolveName(symbol->params[i].first), symbol->params[i].second));
    }
    frame.prefersMembers = false;
    contextualValues.push_back(std::move(frame));
    // A bounded pack's methods read its descriptors from the receiver; a member's own
    // clause about the pack's parameters asks more of the same descriptor.
    std::vector<std::string> packParams;
    if (auto pp = packTypeParams.find(typeName); pp != packTypeParams.end()) packParams = pp->second;
    OrderedMap<std::string, OrderedSet<std::string>> memberBounds = Witnesses::bounds(method.whereClause, packParams);
    OrderedMap<std::string, OrderedSet<std::string>> bounds;
    if (auto pb = packWitnessBounds.find(typeName); pb != packWitnessBounds.end()) {
        for (const auto& [param, needs] : pb->second) {
            OrderedSet<std::string> all = needs;
            if (const OrderedSet<std::string>* more = memberBounds.get(param)) {
                for (const std::string& n : *more) all.add(n);
            }
            bounds.set(param, all);
        }
    }
    IrExpr receiver = var(resolveName(method.receiverName), receiverType);
    OrderedMap<std::string, IrExpr> sources;
    for (const auto& [param, needs] : bounds) sources.set(param, make(arena, IrExprMember{receiver, Witnesses::slot(param), IrTypes::intType()}));
    // A bound on the type's parameter the pack carries no descriptor for arrives after the written parameters.
    if (auto mw = memberWitnesses.find({typeName, witnessMemberKey(typeName, method)}); mw != memberWitnesses.end()) {
        int32_t i = 0;
        for (const MemberWitness& witness : mw->second) {
            if (!witness.passed) {
                if (!witness.param || sources.contains(*witness.param)) continue;
                // Undo describedAs: both owning and trivial slots encode id + 1.
                IrExpr d = *receiverDropSources(typeName, receiver).get(*witness.param);
                IrType number = IrTypes::intType();
                IrExpr zero = make(arena, IrExprIntLiteral{0, number});
                IrExpr negative = make(arena, IrExprBinary{d, IrBinaryOp::LT, zero, IrTypes::boolean()});
                IrExpr negated = make(arena, IrExprBinary{zero, IrBinaryOp::SUB, d, number});
                IrExpr magnitude = make(arena, IrExprIfExpr{negative, negated, d, number});
                sources.set(*witness.param, make(arena, IrExprBinary{magnitude, IrBinaryOp::SUB, make(arena, IrExprIntLiteral{1, number}), number}));
                bounds.set(*witness.param, witness.needs);
                continue;
            }
            std::string slot = "__member_witness_" + std::to_string(i++);
            std::string m = registerName(slot);
            VariableSymbol v;
            v.name = slot;
            v.type = IrTypes::intType();
            v.mutable_ = false;
            table.defineVariable(v);
            memberWitnessParams.emplace_back(m, IrTypes::intType());
            if (!witness.param) continue;
            sources.set(*witness.param, var(m, IrTypes::intType()));
            OrderedSet<std::string> all = bounds.get(*witness.param) ? *bounds.get(*witness.param) : OrderedSet<std::string>{};
            for (const std::string& n : witness.needs) all.add(n);
            bounds.set(*witness.param, all);
        }
    }
    OrderedMap<std::string, TypeRef> refs;
    for (const Param& p : method.params) refs.set(p.name, p.type);
    {
        TypeRefNamed receiverRef;
        receiverRef.name = typeName;
        for (const std::string& p : packParams) {
            TypeRefNamed arg;
            arg.name = p;
            receiverRef.args.push_back(make(arena, std::move(arg)));
        }
        if (!method.receiverArgs.empty()) receiverRef.args = method.receiverArgs;
        refs.set(method.receiverName, make(arena, std::move(receiverRef)));
    }
    std::vector<IrStmt> body;
    {
        struct Restore {
            IrGenerator& self;
            OrderedSet<std::string> savedReactiveNames;
            OrderedMap<std::string, OrderedSet<std::string>> savedLazyDependencies;
            std::optional<std::string> previousOwner;
            OrderedSet<std::string> savedLocalNames;
            ~Restore() {
                self.reactiveNames = std::move(savedReactiveNames);
                self.lazyReactiveDependencies = std::move(savedLazyDependencies);
                self.contextualValues.pop_back();
                self.popNameScope();
                self.table.popScope();
                self.currentTraceOwner = previousOwner;
                self.localNames = std::move(savedLocalNames);
            }
        } restore{*this, savedReactiveNames, savedLazyDependencies, previousOwner, savedLocalNames};
        // A precompiled member keeps its signature and leaves its code to the package interface.
        if (!method.precompiled) {
            OrderedSet<std::string> typeParams;
            for (const std::string& p : packParams) typeParams.add(p);
            for (const std::string& p : method.typeParams) typeParams.add(p);
            std::vector<std::string> generic(typeParams.begin(), typeParams.end());
            OrderedMap<std::string, IrExpr> drops =
                dropSourcesOf(method, generic, receiverTupleType ? OrderedMap<std::string, IrExpr>{} : receiverDropSources(typeName, receiver));
            body = inWitnessScope(bounds, sources, typeParams, refs, method.returnType.ref, [&] {
                if (auto pack = packRequirements.find(typeName); pack != packRequirements.end()) includeRequirements(packParams, pack->second);
                includeRequirements(generic, method.whereClause);
                OrderedMap<std::string, IrExpr> outer = std::exchange(dropSources, drops);
                struct Back {
                    IrGenerator& self;
                    OrderedMap<std::string, IrExpr>& outer;
                    ~Back() { self.dropSources = std::move(outer); }
                } back{*this, outer};
                std::vector<IrStmt> out = receiverTuplePrelude;
                std::vector<IrStmt> own = ownCopies(symbol->name);
                out.insert(out.end(), own.begin(), own.end());
                std::vector<IrStmt> lowered = lowerBody(method.body);
                out.insert(out.end(), lowered.begin(), lowered.end());
                return out;
            });
        }
    }
    IrFunction out;
    out.name = mangled;
    out.params = mangledParams;
    out.params.insert(out.params.end(), memberWitnessParams.begin(), memberWitnessParams.end());
    out.returnType = symbol->returnType;
    out.body = std::move(body);
    for (int32_t i : symbol->sharedParams) out.refParams.add(i);
    for (int32_t i : symbol->exclusiveParams) out.refParams.add(i);
    for (int32_t i : symbol->returnedParams) out.refParams.add(i);
    out.refParams.add(0);
    for (const Param& p : method.params) {
        for (size_t i = 0; i < symbol->params.size() && lentRef(p.type); i++) {
            if (symbol->params[i].first == p.name) out.shownParams.add((int32_t)i);
        }
    }
    out.isFailable = declaredFailable(method);
    if (!receiverTupleType) {
        out.resultParam = droppedResult(typeName, method.returnType.ref);
        out.heldParams = droppedArguments(typeName, method, *symbol);
    }
    out.exclusiveParams = symbol->exclusiveParams;
    // A lent parameter is written in the caller's place, as an exclusive borrow is.
    for (int32_t i : symbol->returnedParams) out.exclusiveParams.add(i);
    std::vector<IrType> paramTypes;
    for (const IrParam& p : out.params) paramTypes.push_back(p.second);
    out.placeParams = placesAmong(paramTypes, out.exclusiveParams);
    out.variadicParam = variadicIndex(method.params, symbol->params);
    out.isPrecompiled = method.precompiled;
    out.isCopied = table.copiedFunctions.contains(mangled);
    return out;
}

/**
 * Records what moving out of an optional owes the optional: a guard in front of
 * the statement, and emptying the optional after it.
 */
void IrGenerator::emptyAfterTake(const Expr& target, const IrExpr& value) {
    if (!irIs<IrTypeNullable>(typeOf(value))) return;
    const ExprIdentifier* owner = as<ExprIdentifier>(target);
    if (!owner) return;
    pendingBefore.push_back(make(arena, IrStmtAssert{make(arena, IrExprBinary{value, IrBinaryOp::NEQ, var("__null", IrTypes::any()), IrTypes::boolean()}),
                                                     make(arena, IrExprStringLiteral{"took a value out of a null optional"})}));
    pendingAfter.push_back(make(arena, IrStmtAssignment{resolveName(owner->name), intoNullable(var("__null", IrTypes::any()), typeOf(value))}));
}

/**
 * The value `take opt.require()` or `opt.take()` moves out of [value], typed as
 * what it holds. An optional of a pack or an array holds a pointer, which the
 * backends' own move (`__take`) empties; any other optional is emptied after.
 */
IrExpr IrGenerator::takenFromOptional(const Expr& target, const IrExpr& value) {
    IrType inner = irCast<IrTypeNullable>(typeOf(value)).inner;
    bool heldByPointer = false;
    if (is<IrExprVar>(value) && is<ExprIdentifier>(target)) {
        if (const IrTypeNamed* n = irAs<IrTypeNamed>(inner)) {
            const StructType* st = table.lookupStruct(n->name);
            heldByPointer = st && !st->isBridge;
        } else {
            heldByPointer = irIs<IrTypeArray>(inner);
        }
    }
    if (!heldByPointer) {
        emptyAfterTake(target, value);
        return make(arena, IrExprNumCast{value, inner});
    }
    pendingBefore.push_back(make(arena, IrStmtAssert{make(arena, IrExprBinary{value, IrBinaryOp::NEQ, var("__null", IrTypes::any()), IrTypes::boolean()}),
                                                     make(arena, IrExprStringLiteral{"took a value out of a null optional"})}));
    return make(arena, IrExprNumCast{call("__take", {value}, typeOf(value)), inner});
}

/** [value] stored into a place declared [declared]: a nullable place gets an explicit conversion. */
IrExpr IrGenerator::intoNullable(const IrExpr& value, const IrType& declared) {
    if (irIs<IrTypeNullable>(declared) && !irEquals(typeOf(value), declared)) return make(arena, IrExprNumCast{value, declared});
    return value;
}

/**
 * Lowers a list of statements, handling friend scope blocks by sharing a name
 * scope across all friend scopes in the same body.
 */
std::vector<IrStmt> IrGenerator::ownCopies(const std::string& owner) {
    std::vector<IrStmt> out;
    const OrderedSet<std::string>* changed = table.changedParameters.get(owner);
    if (!changed) return out;
    for (const std::string& name : *changed) {
        Expr given = make(arena, ExprIdentifier{name});
        IrExpr value = lowerExpr(given);
        // One that is not `Copy` was given away.
        if (same(withImplicitCopy(given, value), value)) continue;
        std::string before = resolveName(name);
        StmtLetDecl own;
        own.name = name;
        own.initializer = given;
        out.push_back(lowerStmt(make(arena, std::move(own))));
        for (ContextFrame& frame : contextualValues) {
            for (IrExpr& known : frame.values) {
                if (const IrExprVar* v = as<IrExprVar>(known); v && v->name == before) known = var(resolveName(name), v->type);
            }
        }
    }
    return out;
}

std::vector<IrStmt> IrGenerator::lowerBody(const std::vector<Stmt>& stmts) {
    bool hasScopes = false;
    for (const Stmt& s : stmts) {
        const StmtScope* scope = as<StmtScope>(s);
        hasScopes = hasScopes || (scope && scope->shared);
    }
    OrderedMap<std::string, std::string>* savedFriendScope = friendNameScope;
    OrderedMap<std::string, std::string> friendScopeStorage;
    if (hasScopes) friendNameScope = &friendScopeStorage;

    // Bindings that persist from one scope block to the next.
    VariableScope friendSymbols;
    std::vector<IrStmt> result;
    for (const Stmt& stmt : stmts) {
        const StmtScope* shared = as<StmtScope>(stmt);
        if (shared && shared->shared) {
            // The shared scope's name scope: one map, shared.
            table.pushScope();
            if (!friendNameScope) failWith(FailureKind::NullPointer, "");
            nameScopes.push_back(*friendNameScope);
            // Restore bindings left by an earlier scope in this body.
            for (const auto& [name, sym] : friendSymbols) table.defineVariable(sym);
            std::vector<IrStmt> lowered;
            for (const Stmt& s : shared->body) lowered.push_back(lowerStmt(s));
            // Hand them on to the next scope in this body.
            table.exportCurrentScope(friendSymbols);
            *friendNameScope = nameScopes.back();
            nameScopes.pop_back();
            table.popScope();
            result.insert(result.end(), lowered.begin(), lowered.end());
        } else {
            // A statement's own pending work must not fall into a block nested inside it.
            std::vector<IrStmt> outerBefore = pendingBefore;
            std::vector<IrStmt> outerAfter = pendingAfter;
            pendingBefore.clear();
            pendingAfter.clear();
            IrStmt lowered = lowerStmt(stmt);
            result.insert(result.end(), pendingBefore.begin(), pendingBefore.end());
            const IrStmtReturn* ret = as<IrStmtReturn>(lowered);
            IrExpr returned = ret ? ret->value : IrExpr{};
            if (returned && !pendingAfter.empty()) {
                // `return opt.take()` of a scalar: the value is held, the optional emptied, then returned.
                std::string held = "__returned_" + std::to_string(returnHoldCounter++);
                bool owns = false;
                if (const StmtReturn* source = as<StmtReturn>(stmt); source && source->value) {
                    owns = ownsBinding(TypeAnnotation{}, source->value, returned);
                }
                IrType type = typeOf(returned);
                result.push_back(make(arena, IrStmtFinDecl{held, type, returned, std::nullopt, false, owns}));
                result.insert(result.end(), pendingAfter.begin(), pendingAfter.end());
                result.push_back(make(arena, IrStmtReturn{var(held, type)}));
            } else {
                result.push_back(lowered);
                result.insert(result.end(), pendingAfter.begin(), pendingAfter.end());
            }
            pendingBefore = std::move(outerBefore);
            pendingAfter = std::move(outerAfter);
        }
    }
    friendNameScope = savedFriendScope;
    return result;
}

std::vector<IrStmt> IrGenerator::ctorResultBody(IrStmtVarDecl* fresh, IrExprVar* self, const IrExpr& callExpr, const IrType& declared) {
    IrExprVar* result = make(arena, IrExprVar{"__constructor_result", declared});
    bool owns = hasOwner(declared) && !borrowsResult(callExpr);
    std::vector<IrStmt> body{IrStmt(fresh), make(arena, IrStmtFinDecl{result->name, declared, callExpr, std::nullopt, false, owns})};
    if (irEquals(declared, self->type)) {
        body.push_back(make(arena, IrStmtIf{make(arena, IrExprBinary{IrExpr(self), IrBinaryOp::EQ, IrExpr(result), IrTypes::boolean()}),
                                            {make(arena, IrStmtExprStmt{call("__take", {IrExpr(self)}, self->type)})},
                                            std::nullopt}));
    }
    body.push_back(make(arena, IrStmtReturn{IrExpr(result)}));
    return body;
}

/** Whether [source] is `x.&` or `x.!`, or an `if`, a `??` or a `catch` with one on some side: what it gives is seen where it is. */
bool IrGenerator::choosesBorrow(const Expr& source) {
    switch (source.kind()) {
        case ExprKind::Grouping: return choosesBorrow(cast<ExprGrouping>(source).expr);
        case ExprKind::Isolated: return isBorrow(cast<ExprIsolated>(source).op);
        case ExprKind::IfExpr: return choosesBorrow(cast<ExprIfExpr>(source).thenExpr) || choosesBorrow(cast<ExprIfExpr>(source).elseExpr);
        case ExprKind::NullCoalesce: return choosesBorrow(cast<ExprNullCoalesce>(source).left) || choosesBorrow(cast<ExprNullCoalesce>(source).right);
        case ExprKind::CatchExpr: return choosesBorrow(cast<ExprCatchExpr>(source).expr) || choosesBorrow(cast<ExprCatchExpr>(source).fallback);
        default: return false;
    }
}

bool IrGenerator::ownsBinding(const TypeAnnotation& annotation, const Expr& source, const IrExpr& lowered) {
    if (is<TypeRefReference>(annotation.ref)) return false;
    if (const ExprIsolated* iso = as<ExprIsolated>(source); iso && isBorrow(iso->op)) return false;
    const IrExprCall* loweredCall = as<IrExprCall>(lowered);
    // `V.Empty` reads like a member but builds a value, which the binding owns.
    bool built = (loweredCall && loweredCall->name == "__isolated") || is<IrExprStructCtor>(lowered);
    if ((is<ExprMember>(source) || is<ExprIndex>(source) || is<ExprDeref>(source)) && !built) return false;
    if (is<IrExprVar>(lowered) || is<IrExprMember>(lowered) || is<IrExprIndex>(lowered) || is<IrExprTupleAccess>(lowered)) return false;
    if (loweredCall && loweredCall->name == "__deref") return false;
    // `inject T` answers the program's one instance; a binding only names it.
    if (loweredCall && loweredCall->name == "__inject") return false;
    // `if c then held else made()` and `held ?? made()` own their value only
    // when each side does, or when what a place holds is copied for them.
    bool chosen = is<IrExprIfExpr>(lowered) || (loweredCall && loweredCall->name == Intrinsics::NULL_COALESCE);
    if (chosen && leavesPlace(lowered) && (!copiedWhereStored(typeOf(lowered)) || lentRef(annotation.ref) || choosesBorrow(source))) return false;
    if (borrowsResult(lowered)) return false;
    if (const IrExprMethodCall* m = as<IrExprMethodCall>(lowered)) {
        if (const IrTypeNamed* n = irAs<IrTypeNamed>(typeOf(m->target))) {
            const SpecMethodSig* sig = table.lookupSpecMethod(n->name, m->name);
            if (borrowedRef(sig ? sig->returnTypeRef : TypeRef{})) return false;
        }
    }
    IrType type = typeOf(lowered);
    if (irIs<IrTypePointer>(type)) {
        return loweredCall && (loweredCall->name == "__alloc" || loweredCall->name == "__allocBuffer" || loweredCall->name == "__take");
    }
    return hasOwner(type);
}

/** Whether a value of [type] is a block which one place owns, and frees. */
bool IrGenerator::hasOwner(const IrType& type) {
    switch (type.kind()) {
        case IrTypeKind::Named: {
            const std::string& name = irCast<IrTypeNamed>(type).name;
            const StructType* st = table.lookupStruct(name);
            return (st && !st->isBridge) || table.lookupSpec(name) || table.lookupSlot(name);
        }
        case IrTypeKind::Array:
        case IrTypeKind::Function:
            return true;
        case IrTypeKind::Tuple: return table.conformsTo("Int", "Copy");
        case IrTypeKind::Nullable: {
            const IrType& inner = irCast<IrTypeNullable>(type).inner;
            return hasOwner(inner);
        }
        default:
            return false;
    }
}

/**
 * The parts of [lowered], a tuple a pattern takes apart, that the pattern's
 * bindings take over: those the tuple owns. One declared a borrow (`(T&, Int)`)
 * and one written as a place nobody took it from stay where they are.
 */
std::vector<bool> IrGenerator::takenParts(const IrExpr& lowered) {
    IrType type = typeOf(lowered);
    const IrTypeTuple* tuple = irAs<IrTypeTuple>(type);
    if (!tuple) return {};
    const IrExprTupleLit* literal = as<IrExprTupleLit>(lowered);
    std::vector<bool> taken;
    for (size_t i = 0; i < tuple->elements.size(); i++) {
        const IrType& part = tuple->elements[i];
        bool lent = tuple->lends(i);
        if (literal && leavesPlace(literal->elements[i]) && !copiedWhereStored(part)) lent = true;
        taken.push_back(!lent && (hasOwner(part) || irIs<IrTypeAny>(part)));
    }
    return taken;
}

/** Whether returning [value] would hand the caller something this function does not own. */
bool IrGenerator::returnsUnownedPlace(const Expr& value) {
    switch (value.kind()) {
        case ExprKind::Grouping: return returnsUnownedPlace(cast<ExprGrouping>(value).expr);
        case ExprKind::Member:
        case ExprKind::Index:
        case ExprKind::Deref:
            return true;
        case ExprKind::Identifier: {
            std::optional<int32_t> index = table.variableScopeIndex(cast<ExprIdentifier>(value).name);
            return index && *index == 0;
        }
        // What a call lends stays its owner's, as a place does.
        case ExprKind::Call:
        case ExprKind::MethodCall:
        case ExprKind::Inject:
            return lendsResult(value) != nullptr;
        default:
            return false;
    }
}

/** Whether [expr] yields a value some place still owns (directly or through a branch). */
bool IrGenerator::leavesPlace(const IrExpr& expr) {
    switch (expr.kind()) {
        case IrExprKind::Var: return cast<IrExprVar>(expr).name != "__null";
        case IrExprKind::Member:
        case IrExprKind::Index:
        case IrExprKind::TupleAccess:
            return true;
        case IrExprKind::IfExpr: return leavesPlace(cast<IrExprIfExpr>(expr).thenExpr) || leavesPlace(cast<IrExprIfExpr>(expr).elseExpr);
        case IrExprKind::Call: {
            const IrExprCall& c = cast<IrExprCall>(expr);
            if (c.name == Intrinsics::NULL_COALESCE) return leavesPlace(c.args[0]) || leavesPlace(c.args[1]);
            return c.name == "__deref" || borrowsResult(expr);
        }
        default: return false;
    }
}

IrExpr IrGenerator::withBindingCopy(const TypeAnnotation& annotation, const Expr& source, const IrExpr& lowered, bool holdsShared /*= false*/,
                                    bool holdsMutable /*= false*/) {
    // A name for the program's one instance names it where it is.
    if (lentRef(annotation.ref) || is<ExprInject>(source)) return lowered;
    // `fin a = view()` and `let m = counterOf(bag)` hold the borrow the call
    // lends; only a binding of its own value copies it.
    const TypeRefReference* lent = annotation.isExplicit() ? nullptr : lentResult(lowered);
    if (!lent && !annotation.isExplicit()) lent = lendsResult(source);
    // `let seen = found` names what a `found: Box&?` borrows.
    if (!lent && !annotation.isExplicit() && irIs<IrTypeNullable>(typeOf(lowered))) lent = lentRef(declaredRefOf(source));
    // `let (id, box) = walk.next()` holds a part that is a mutable borrow. Read into any other name it is a copy.
    if (!lent && !annotation.isExplicit() && holdsMutable && lendsPart(lowered)) return lowered;
    // One that may be missing (`T!?`) is looked at through a `fin` too.
    bool exclusive = lent && lent->kind == RefKind::MUTABLE && !irIs<IrTypeNullable>(typeOf(lowered));
    if (lent && (exclusive ? holdsMutable : holdsShared)) return lowered;
    if (choosesBorrow(source)) return lowered;
    return withImplicitCopy(source, lowered);
}

/** Whether [expr] reads a part of a tuple that is a mutable borrow. */
bool IrGenerator::lendsPart(const IrExpr& expr) {
    const IrExprTupleAccess* part = as<IrExprTupleAccess>(expr);
    const IrTypeTuple* tuple = part ? irAs<IrTypeTuple>(typeOf(part->target)) : nullptr;
    const RefKind* kind = tuple ? tuple->lent.get(part->index) : nullptr;
    return kind && *kind == RefKind::MUTABLE;
}

bool IrGenerator::borrowsResult(const IrExpr& expr) {
    switch (expr.kind()) {
        case IrExprKind::Call: {
            const FunctionSymbol* f = table.lookupFunction(cast<IrExprCall>(expr).name);
            return borrowedRef(f ? f->returnTypeRef : TypeRef{});
        }
        case IrExprKind::CatchExpr: return borrowsResult(cast<IrExprCatchExpr>(expr).expr);
        case IrExprKind::NumCast: return borrowsResult(cast<IrExprNumCast>(expr).value);
        default: return false;
    }
}

/** The borrow in a declared result: `T&`, or the one an optional `T&?` holds; null where it is a value. */
const TypeRefReference* IrGenerator::lentRef(const TypeRef& ref) {
    if (const TypeRefNullable* optional = as<TypeRefNullable>(ref)) return as<TypeRefReference>(optional->inner);
    return as<TypeRefReference>(ref);
}

/** The borrow a call to a function declared to return `T&`, `T!` or an optional one lends, or null. */
const TypeRefReference* IrGenerator::lentResult(const IrExpr& expr) {
    const IrExprCall* lowered = as<IrExprCall>(expr);
    const FunctionSymbol* f = lowered ? table.lookupFunction(lowered->name) : nullptr;
    return f ? lentRef(f->returnTypeRef) : nullptr;
}

/**
 * The borrow [source] lends when it is a call declared to answer one (`T&` or
 * `T!`): a function's (`view()`) or a member's (`list.get(i)`), the member read
 * off the receiver's declared type. Null for any other expression.
 */
const TypeRefReference* IrGenerator::lendsResult(const Expr& source) {
    if (const ExprCall* call = as<ExprCall>(source)) {
        const FunctionSymbol* f = table.lookupFunction(call->callee);
        return f ? lentRef(f->returnTypeRef) : nullptr;
    }
    if (const ExprMethodCall* call = as<ExprMethodCall>(source)) return lentRef(memberRefOf(call->target, call->name));
    // The program keeps its one instance of what is not made anew for each `inject`.
    if (const ExprInject* inject = as<ExprInject>(source)) {
        const Definition* definition = table.definitions.only(inject->typeName);
        if (!definition || definition->lifetime != ProviderLifetime::SOLO) return nullptr;
        return make(arena, TypeRefReference{RefKind::MUTABLE, make(arena, TypeRefNamed{inject->typeName})});
    }
    return nullptr;
}

/** Whether a declared result type hands back a borrow rather than a value the caller owns. */
bool IrGenerator::borrowedRef(const TypeRef& ref) { return IrTypes::borrowed(ref); }

IrExpr IrGenerator::withImplicitCopy(const Expr& source, const IrExpr& lowered) {
    // A conditional binds whichever branch it took, so each branch is bound as it would be on its own.
    if (const ExprGrouping* g = as<ExprGrouping>(source)) return withImplicitCopy(g->expr, lowered);
    // Marked to be copied already.
    if (const IrExprCall* marked = as<IrExprCall>(lowered); marked && marked->name == OwnershipCleanup::WITNESS_COPY) return lowered;
    const ExprIfExpr* sourceIf = as<ExprIfExpr>(source);
    const IrExprIfExpr* loweredIf = as<IrExprIfExpr>(lowered);
    if (sourceIf && loweredIf) {
        IrExprIfExpr c = *loweredIf;
        c.thenExpr = withImplicitCopy(sourceIf->thenExpr, loweredIf->thenExpr);
        c.elseExpr = withImplicitCopy(sourceIf->elseExpr, loweredIf->elseExpr);
        return make(arena, std::move(c));
    }
    // `a ?? b` is one of two values too, and an optional borrow lends the first.
    const ExprNullCoalesce* sourceOr = as<ExprNullCoalesce>(source);
    if (const IrExprCall* choice = as<IrExprCall>(lowered); sourceOr && choice && choice->name == Intrinsics::NULL_COALESCE) {
        IrExprCall c = *choice;
        const IrTypeNullable* optional = irAs<IrTypeNullable>(c.type);
        bool copies = copiedByValue(optional ? optional->inner : c.type);
        for (size_t i = 0; i < c.args.size(); i++) {
            IrExpr own = withImplicitCopy(i == 0 ? sourceOr->left : sourceOr->right, c.args[i]);
            bool shared = copies && same(own, c.args[i]) && leavesPlace(own);
            c.args[i] = shared ? call("__isolated", {own}, typeOf(own)) : own;
        }
        return make(arena, std::move(c));
    }
    // A place is someone else's value, and so is what a call lends (`view()`
    // of `func view(): Box&`): a new owner gets a copy of either. `::none` is
    // the place `Entity::none` is.
    bool place = is<ExprIdentifier>(source) || is<ExprMember>(source) || is<ExprIndex>(source) || is<ExprDeref>(source) ||
                 is<ExprTupleAccess>(source) || (is<ExprInferredMember>(source) && is<IrExprVar>(lowered));
    if (!place && !lentResult(lowered) && !lendsResult(source)) return lowered;
    // `Shape.Dot` reads as a member, and builds the value; a part a pattern moved out is already its own.
    if (is<IrExprStructCtor>(lowered) || (is<IrExprCall>(lowered) && cast<IrExprCall>(lowered).name == "__take")) return lowered;
    IrType type = typeOf(lowered);
    if (irIs<IrTypeFunction>(type)) return call("__isolated", {lowered}, type);
    // A value of a type parameter is an erased slot; the copy is the concrete type's clone, through the descriptor.
    if (std::optional<std::string> param = witnessParamOf(source)) {
        const OrderedSet<std::string>* needs = witnessBounds.get(*param);
        if (needs && needs->contains(Witnesses::CLONE)) {
            const IrExpr* descriptor = witnessSources.get(*param);
            if (!descriptor) failWith(FailureKind::NoSuchElement, "Key " + *param + " is missing in the map.");
            return witnessCall("__witness_clone", {*descriptor, lowered}, type);
        }
    }
    if (irIs<IrTypeTuple>(type) || irIs<IrTypeNullable>(type)) return copiedByValue(type) ? call("__isolated", {lowered}, type) : lowered;
    const IrTypeNamed* n = irAs<IrTypeNamed>(type);
    if (!n) return lowered;
    if (table.lookupEnum(n->name) || table.lookupFail(n->name)) return lowered;
    if (!table.conformsTo(n->name, "Copy")) return lowered;
    return call("__isolated", {lowered}, type);
}

/**
 * The in-place call a `op=` should become, or none to keep the desugaring: when
 * the receiver's type declares `oper+=`, the call it asked for is rebuilt.
 */
IrStmt IrGenerator::inPlaceCompound(const std::optional<TokenType>& compoundOp, const Expr& desugared, const IrType& targetType) {
    if (!compoundOp) return IrStmt{};
    const IrTypeNamed* n = irAs<IrTypeNamed>(targetType);
    if (!n) return IrStmt{};
    const ExprBinary* binary = as<ExprBinary>(desugared);
    if (!binary) return IrStmt{};
    std::optional<std::string> member = compoundAssignName(*compoundOp);
    if (!member) return IrStmt{};
    IrExpr receiver = lowerExpr(binary->left);
    IrExpr operand = lowerExpr(binary->right);
    std::optional<std::string> mangled = table.lookupOperator(n->name, *member, operandKeyOf(typeOf(operand)), literalOperandOf(binary->right));
    if (!mangled) return IrStmt{};
    mangled = typedOperator(*n, *mangled);
    const FunctionSymbol* func = table.lookupFunction(*mangled);
    if (!func) return IrStmt{};
    return make(arena, IrStmtExprStmt{call(*mangled, {receiver, operandAt(operand, *n, *func)}, func->returnType)});
}

/** An operator's operand read at the type its member declares, when it is an untyped literal at its default width. */
IrExpr IrGenerator::operandAt(const IrExpr& operand, const IrTypeNamed& receiver, const FunctionSymbol& func) {
    if (func.params.size() < 2) return operand;
    // The operator's parameter reads the receiver's arguments: `bag += null` on a `Bag<Int?>`.
    IrType bound = instantiateMember(arena, table, receiver, func).params[1].second;
    if (irIs<IrTypeAny>(func.params[1].second)) return seenAsBound(coerceToFloat(operand, bound), func.params[1].second, bound);
    const IrType& wanted = func.params[1].second;
    IrType have = typeOf(operand);
    if (irEquals(wanted, have) || !IrTypes::isNumeric(wanted) || !IrTypes::isNumeric(have)) return operand;
    if (!isUntypedIntConstant(operand)) return operand;
    return coerceToFloat(operand, wanted);
}

/** `PLUS` -> `oper+=`, and the rest of the compound-assignment family. */
std::optional<std::string> IrGenerator::compoundAssignName(TokenType op) {
    switch (op) {
        case TokenType::PLUS: return std::string("oper+=");
        case TokenType::MINUS: return std::string("oper-=");
        case TokenType::STAR: return std::string("oper*=");
        case TokenType::SLASH: return std::string("oper/=");
        case TokenType::PERCENT: return std::string("oper%=");
        case TokenType::AMP: return std::string("oper&=");
        case TokenType::PIPE: return std::string("oper|=");
        case TokenType::CARET: return std::string("oper^=");
        case TokenType::SHIFT_LEFT: return std::string("oper<<=");
        case TokenType::SHIFT_RIGHT: return std::string("oper>>=");
        case TokenType::SHIFT_RIGHT_UNSIGNED: return std::string("oper>>>=");
        default: return std::nullopt;
    }
}

/**
 * `for x in xs` over an `Indexed` collection: by position. The collection is
 * evaluated once; `xs.size` is read before every row, and the row is `xs.get(i)`.
 * One made for the loop ([owned]) goes with it.
 */
IrStmt IrGenerator::lowerIndexedWalk(const StmtFor& stmt, const IrExpr& iterable, const IrType& element, bool owned) {
    int32_t line = stmt.line;
    int32_t column = stmt.column;
    table.pushScope();
    pushNameScope();
    // Named after the loop's position: a nested walk is written elsewhere.
    std::string collectionName = "__walked_" + std::to_string(line) + "_" + std::to_string(column);
    std::string positionName = "__walk_at_" + std::to_string(line) + "_" + std::to_string(column);
    std::string collection = registerName(collectionName);
    IrType iterableType = typeOf(iterable);
    {
        VariableSymbol v;
        v.name = collectionName;
        v.type = iterableType;
        v.mutable_ = false;
        table.defineVariable(v);
    }
    std::string position = registerName(positionName);
    {
        VariableSymbol v;
        v.name = positionName;
        v.type = IrTypes::intType();
        v.mutable_ = true;
        table.defineVariable(v);
    }
    Expr walked = make(arena, ExprIdentifier{collectionName, line, column});
    ExprMember sizeMember;
    sizeMember.target = walked;
    sizeMember.name = "size";
    sizeMember.line = line;
    sizeMember.column = column;
    IrExpr size = lowerExpr(make(arena, std::move(sizeMember)));
    ExprMethodCall getCall;
    getCall.target = walked;
    getCall.name = "get";
    getCall.args = {make(arena, ExprIdentifier{positionName, line, column})};
    getCall.line = line;
    getCall.column = column;
    IrExpr read = lowerExpr(make(arena, std::move(getCall)));
    std::string row = registerLocal(stmt.name);
    {
        VariableSymbol v;
        v.name = stmt.name;
        v.type = element;
        v.mutable_ = false;
        table.defineVariable(v);
    }
    std::optional<std::string> index;
    if (stmt.indexName) {
        index = registerLocal(*stmt.indexName);
        VariableSymbol v;
        v.name = *stmt.indexName;
        v.type = IrTypes::intType();
        v.mutable_ = false;
        table.defineVariable(v);
    }
    TypeRef savedRef = declareAs(stmt.name, memberRefOf(stmt.iterable, "get"));
    std::vector<IrStmt> body = rewriteContinuesForIndex(lowerBody(stmt.body), position, stmt.label);
    declareAs(stmt.name, savedRef);
    popNameScope();
    table.popScope();
    IrExpr at = var(position, IrTypes::intType());
    IrStmt advance = make(arena, IrStmtAssignment{position, make(arena, IrExprBinary{at, IrBinaryOp::ADD, make(arena, IrExprIntLiteral{1}), IrTypes::intType()})});
    std::vector<IrStmt> loopBody{make(arena, IrStmtFinDecl{row, element, read})};
    if (index) loopBody.push_back(make(arena, IrStmtFinDecl{*index, IrTypes::intType(), at}));
    loopBody.insert(loopBody.end(), body.begin(), body.end());
    loopBody.push_back(advance);
    std::vector<IrStmt> scope{
        make(arena, IrStmtFinDecl{collection, iterableType, iterable, std::nullopt, false, owned}),
        make(arena, IrStmtVarDecl{position, IrTypes::intType(), make(arena, IrExprIntLiteral{0}), std::nullopt, true}),
        make(arena, IrStmtWhile{make(arena, IrExprBinary{at, IrBinaryOp::LT, size, IrTypes::boolean()}), std::move(loopBody), stmt.label}),
    };
    return make(arena, IrStmtScope{std::move(scope)});
}

/**
 * [stmts] with every `continue` of the loop labelled [label] advancing [index]
 * first, as falling off the end of the body does.
 */
std::vector<IrStmt> IrGenerator::rewriteContinuesForIndex(const std::vector<IrStmt>& stmts, const std::string& index,
                                                         const std::optional<std::string>& label, bool nested /*= false*/) {
    std::vector<IrStmt> out;
    out.reserve(stmts.size());
    for (const IrStmt& s : stmts) out.push_back(rewriteContinueForIndex(s, index, label, nested));
    return out;
}

IrStmt IrGenerator::rewriteContinueForIndex(const IrStmt& stmt, const std::string& index, const std::optional<std::string>& label, bool nested) {
    IrStmt increment = make(arena, IrStmtAssignment{index, make(arena, IrExprBinary{var(index, IrTypes::intType()), IrBinaryOp::ADD,
                                                                                     make(arena, IrExprIntLiteral{1}), IrTypes::intType()})});
    auto inner = [&](const std::vector<IrStmt>& body) { return !label ? body : rewriteContinuesForIndex(body, index, label, true); };
    auto same = [&](const std::vector<IrStmt>& body) { return rewriteContinuesForIndex(body, index, label, nested); };
    switch (stmt.kind()) {
        case IrStmtKind::Continue: {
            const IrStmtContinue& c = cast<IrStmtContinue>(stmt);
            bool ours = !c.label ? !nested : c.label == label;
            if (ours) return make(arena, IrStmtScope{{increment, stmt}});
            return stmt;
        }
        case IrStmtKind::While: {
            IrStmtWhile c = cast<IrStmtWhile>(stmt);
            c.body = inner(c.body);
            return make(arena, std::move(c));
        }
        case IrStmtKind::For: {
            IrStmtFor c = cast<IrStmtFor>(stmt);
            c.body = inner(c.body);
            return make(arena, std::move(c));
        }
        case IrStmtKind::ForEach: {
            IrStmtForEach c = cast<IrStmtForEach>(stmt);
            c.body = inner(c.body);
            return make(arena, std::move(c));
        }
        case IrStmtKind::Loop: {
            IrStmtLoop c = cast<IrStmtLoop>(stmt);
            c.body = inner(c.body);
            return make(arena, std::move(c));
        }
        case IrStmtKind::If: {
            IrStmtIf c = cast<IrStmtIf>(stmt);
            c.thenBranch = same(c.thenBranch);
            if (c.elseBranch) c.elseBranch = same(*c.elseBranch);
            return make(arena, std::move(c));
        }
        case IrStmtKind::Scope: {
            IrStmtScope c = cast<IrStmtScope>(stmt);
            c.body = same(c.body);
            return make(arena, std::move(c));
        }
        case IrStmtKind::When: {
            IrStmtWhen c = cast<IrStmtWhen>(stmt);
            for (IrWhenBranch& b : c.branches) b.body = same(b.body);
            if (c.elseBranch) c.elseBranch = same(*c.elseBranch);
            return make(arena, std::move(c));
        }
        case IrStmtKind::Try: {
            IrStmtTry c = cast<IrStmtTry>(stmt);
            c.body = same(c.body);
            if (c.catchBody) c.catchBody = same(*c.catchBody);
            return make(arena, std::move(c));
        }
        default:
            return stmt;
    }
}

OrderedMap<std::string, const VariableSymbol*> IrGenerator::narrowedBy(const Expr& condition, bool outcome) {
    OrderedMap<std::string, const VariableSymbol*> out;
    for (const std::string& name : OptionalNarrowing::proven(condition, outcome)) {
        const VariableSymbol* symbol = table.lookupVariable(name);
        if (symbol && OptionalNarrowing::narrowable(symbol)) out.set(name, symbol);
    }
    return out;
}

/** The optional `.require()` / `.take()` asks: its receiver, read without narrowing. */
IrExpr IrGenerator::lowerUnwrapReceiver(const Expr& target) {
    const ExprIdentifier* id = as<ExprIdentifier>(target);
    if (!id) return lowerExpr(target);
    struct Restore {
        IrGenerator& self;
        OrderedMap<std::string, const VariableSymbol*> saved;
        ~Restore() { self.narrowed = std::move(saved); }
    } restore{*this, narrowed};
    narrowed.remove(id->name);
    return lowerExpr(target);
}

/** The binding [name] names, if a test proved it non-null here. */
const VariableSymbol* IrGenerator::narrowedBinding(const std::string& name) {
    const VariableSymbol* const* n = narrowed.get(name);
    if (!n) return nullptr;
    return *n == table.lookupVariable(name) ? *n : nullptr;
}

IrStmt IrGenerator::lowerStmt(const Stmt& stmt) {
    OrderedMap<std::string, const VariableSymbol*> saved = narrowed;
    IrStmt lowered = lowerStmtInner(stmt);
    // Only an `if` that cannot fall through one way proves something for the rest of the block.
    narrowed = std::move(saved);
    if (const StmtIf* s = as<StmtIf>(stmt)) {
        for (const auto& [name, symbol] : narrowedAfter(*s)) narrowed.set(name, symbol);
    }
    return lowered;
}

OrderedMap<std::string, const VariableSymbol*> IrGenerator::narrowedAfter(const StmtIf& stmt) {
    bool thenExits = OptionalNarrowing::exits(stmt.thenBranch);
    bool elseExits = stmt.elseBranch ? OptionalNarrowing::exits(*stmt.elseBranch) : false;
    if (thenExits && !elseExits) return narrowedBy(stmt.condition, false);
    if (elseExits && !thenExits) return narrowedBy(stmt.condition, true);
    return {};
}

}  // namespace azora
