// IrGenerator: lowerExpr itself (the dispatch) and its branches
// for literals and aggregates, pointers, ownership operators, indexing, member
// reads, method calls, templates, tuples, conditionals, lambdas and slices.
#include "ir/ir_generator.h"

#include "base/failure.h"
#include "base/numbers.h"
#include "base/text.h"
#include "frontend/ast_util.h"
#include "ir/mangling.h"
#include "semantic/spec_members.h"
#include "semantic/member_types.h"
#include "semantic/program_passes.h"
#include "semantic/variadic_monomorphizer.h"

namespace azora {

IrExpr IrGenerator::lowerExpr(const Expr& expr) {
    switch (expr.kind()) {
        // What is expected of one of these is expected of the value it hands on.
        case ExprKind::InferredMember:
        case ExprKind::NamedArg:
        case ExprKind::Grouping:
        case ExprKind::Isolated:
        case ExprKind::NullCoalesce:
        case ExprKind::IfExpr:
        case ExprKind::CatchExpr:
        case ExprKind::TryPropagate:
        case ExprKind::Seal:
            return lowerExprInner(expr);
        default: break;
    }
    // Of any other nothing more is: its parts stand elsewhere.
    struct Saved {
        IrGenerator& self;
        TypeRef expected;
        TypeRef built;
        ~Saved() {
            self.expectedRef = expected;
            self.builtRef = built;
        }
    } saved{*this, expectedRef, builtRef};
    builtRef = std::exchange(expectedRef, TypeRef{});
    IrExpr lowered = lowerExprInner(expr);
    if (notesViews) specsIn(typeOf(lowered), viewedSpecs);
    return lowered;
}

IrExpr IrGenerator::lowerExprInner(const Expr& expr) {
    switch (expr.kind()) {
        case ExprKind::None: AZORA_UNREACHABLE();
        // The resolver already decided which type the dot meant; lowering reads that answer.
        case ExprKind::InferredMember: {
            const ExprInferredMember& e = cast<ExprInferredMember>(expr);
            return lowerInferredMember(e, table.lookupInferredMember(e));
        }
        // Only a macro arm taking `[...${key: value}]` can consume one; reaching here means none matched.
        case ExprKind::MapEntryArg:
            fail("line " + std::to_string(cast<ExprMapEntryArg>(expr).line) + ": 'key: value' is only an argument of a macro that takes " +
                 "'[...${key: value}]' - no macro arm matched this invocation");
        case ExprKind::IntLiteral: {
            const ExprIntLiteral& e = cast<ExprIntLiteral>(expr);
            IrExpr literal = make(arena, IrExprIntLiteral{e.value, IrTypes::defaultInt(), e.magnitude ? e.magnitude : e.text});
            if (e.magnitude || e.value > INT32_MAX || e.value < INT32_MIN) wideLiterals.emplace_back(literal, e.line);
            return literal;
        }
        case ExprKind::DoubleLiteral: {
            const ExprDoubleLiteral& e = cast<ExprDoubleLiteral>(expr);
            return make(arena, IrExprDoubleLiteral{e.value, IrTypes::defaultFloat(), e.text});
        }
        case ExprKind::StringLiteral: return make(arena, IrExprStringLiteral{cast<ExprStringLiteral>(expr).value});
        case ExprKind::BoolLiteral: return make(arena, IrExprBoolLiteral{cast<ExprBoolLiteral>(expr).value});
        case ExprKind::NullLiteral: return var("__null", IrTypes::any());
        case ExprKind::NamedArg: return lowerExpr(cast<ExprNamedArg>(expr).value);
        case ExprKind::Cast: return lowerCast(cast<ExprCast>(expr));
        case ExprKind::IsCheck: return lowerIsCheck(cast<ExprIsCheck>(expr));
        case ExprKind::InlineForArgs:
            fail("'inline for' argument reached IR generation at line " + std::to_string(cast<ExprInlineForArgs>(expr).line));
        case ExprKind::InCheck: return lowerInCheck(cast<ExprInCheck>(expr));
        case ExprKind::NullCoalesce: return lowerNullCoalesce(cast<ExprNullCoalesce>(expr));
        case ExprKind::SafeMember: return lowerSafeMember(cast<ExprSafeMember>(expr));
        case ExprKind::CharLiteral: return make(arena, IrExprCharLiteral{cast<ExprCharLiteral>(expr).value});
        case ExprKind::Identifier: return lowerIdentifier(cast<ExprIdentifier>(expr));
        case ExprKind::UpperScopeAccess: {
            const ExprUpperScopeAccess& e = cast<ExprUpperScopeAccess>(expr);
            const VariableSymbol* sym = table.lookupVariableInUpperScope(e.name, e.depth);
            if (!sym) failWith(FailureKind::NullPointer, "");
            return var(resolveUpperName(e.name, e.depth), sym->type);
        }
        case ExprKind::Unary: return lowerUnary(cast<ExprUnary>(expr));
        case ExprKind::IncDec: return lowerIncDec(cast<ExprIncDec>(expr));
        case ExprKind::Binary: return lowerBinary(cast<ExprBinary>(expr));
        case ExprKind::Call: return lowerCall(cast<ExprCall>(expr));
        case ExprKind::Grouping: return lowerExpr(cast<ExprGrouping>(expr).expr);
        case ExprKind::Range: return lowerRangeValue(cast<ExprRange>(expr));
        case ExprKind::ArrayLiteral: return lowerArrayLiteral(cast<ExprArrayLiteral>(expr));
        case ExprKind::SetLiteral: {
            std::vector<IrExpr> elems;
            for (const Expr& e : cast<ExprSetLiteral>(expr).elements) elems.push_back(lowerKept(e));
            IrType elemType = elems.empty() ? IrTypes::any() : typeOf(elems.front());
            return make(arena, IrExprSetLit{std::move(elems), make(arena, IrTypeSet{elemType})});
        }
        case ExprKind::MapLit: return lowerMapLit(cast<ExprMapLit>(expr));
        case ExprKind::Alloc: {
            Expr written = allocatedConstruction(arena, table, cast<ExprAlloc>(expr).value);
            IrExpr value = lowerExpr(written);
            if (!irIs<IrTypeArray>(typeOf(value))) value = withImplicitCopy(written, value);
            // alloc [a, b, c] -> pointer to element type (buffer for arithmetic).
            IrType valueType = typeOf(value);
            const IrTypeArray* a = irAs<IrTypeArray>(valueType);
            return call("__alloc", {value}, make(arena, IrTypePointer{a ? a->element : valueType, false}));
        }
        case ExprKind::Deref: {
            IrExpr target = lowerExpr(cast<ExprDeref>(expr).target);
            IrType targetType = typeOf(target);
            if (const IrTypeNamed* n = irAs<IrTypeNamed>(targetType)) {
                if (std::optional<std::string> mangled = table.lookupMethod(n->name, "oper.*")) {
                    const FunctionSymbol* f = table.lookupFunction(*mangled);
                    if (!f) failWith(FailureKind::NullPointer, "");
                    return call(*mangled, {target}, instantiateMember(arena, table, *n, *f).returnType);
                }
            }
            const IrTypePointer* p = irAs<IrTypePointer>(targetType);
            return call("__deref", {target}, p ? p->inner : IrTypes::any());
        }
        case ExprKind::Isolated: return lowerIsolated(cast<ExprIsolated>(expr));
        case ExprKind::Await: {
            IrExpr task = lowerExpr(cast<ExprAwait>(expr).value);
            IrType type = typeOf(task);
            IrType resultType = IrTypes::any();
            if (const IrTypeTask* t = irAs<IrTypeTask>(type)) resultType = t->result;
            else if (const IrTypeFunction* f = irAs<IrTypeFunction>(type)) resultType = f->ret;
            // The checker requires a direct await for an exclusive borrow.
            // Its inline call already returns the result, including Unit.
            if (const IrExprCall* call = as<IrExprCall>(task)) {
                const FunctionSymbol* func = table.lookupFunction(call->name);
                if (func && func->isTask && !func->exclusiveParams.empty()) {
                    IrExprCall direct = *call;
                    direct.type = resultType;
                    return make(arena, std::move(direct));
                }
            }
            return make(arena, IrExprAwait{task, resultType});
        }
        case ExprKind::Inject: {
            const std::string& typeName = cast<ExprInject>(expr).typeName;
            // A `factory` builds a value for each `inject`, and whoever asked owns it.
            const Definition* definition = table.definitions.only(typeName);
            if (definition && definition->lifetime == ProviderLifetime::FACTORY) {
                return lowerExpr(make(arena, ExprCall{definition->builder, {}, expr.line(), expr.column()}));
            }
            return call("__inject", {make(arena, IrExprStringLiteral{typeName})}, named(typeName));
        }
        case ExprKind::Spread: return make(arena, IrExprSpread{lowerExpr(cast<ExprSpread>(expr).array)});
        case ExprKind::Index: return lowerIndex(cast<ExprIndex>(expr));
        case ExprKind::Member: return lowerMember(cast<ExprMember>(expr));
        case ExprKind::MethodCall: return lowerMethodCall(cast<ExprMethodCall>(expr));
        case ExprKind::StringTemplate: return lowerStringTemplate(cast<ExprStringTemplate>(expr));
        case ExprKind::TupleLit: {
            const ExprTupleLit& e = cast<ExprTupleLit>(expr);
            const IrTypeTuple* expected = e.contextualType ? irAs<IrTypeTuple>(resolveType(e.contextualType)) : nullptr;
            if (expected && expected->elements.size() != e.elements.size()) expected = nullptr;
            TypeRef declared = expected ? e.contextualType : stripRef(builtRef);
            if (const TypeRefFailable* failable = as<TypeRefFailable>(declared)) declared = failable->ok;
            if (const TypeRefNullable* optional = as<TypeRefNullable>(declared)) declared = optional->inner;
            std::vector<IrExpr> elems;
            IrTypeTuple type;
            for (size_t i = 0; i < e.elements.size(); i++) {
                TypeRef part = tuplePartRef(declared, (int32_t)i);
                const TypeRefNullable* optional = as<TypeRefNullable>(part);
                // A tuple in this one is declared as the part it is.
                bool tuple = (bool)tuplePartRef(optional ? optional->inner : part, 0);
                auto written = [&] { return lowerKept(e.elements[i]); };
                IrExpr lowered = tuple ? expecting(part, written) : written();
                if (const TypeRefReference* viewed = IrTypes::borrowOf(part)) {
                    type.lent.set((int32_t)i, viewed->kind);
                } else if (lendsResult(e.elements[i]) || is<ExprIfExpr>(e.elements[i])) {
                    lowered = withImplicitCopy(e.elements[i], lowered);
                }
                elems.push_back(expected ? coerceToFloat(lowered, expected->elements[i]) : lowered);
            }
            for (const IrExpr& el : elems) type.elements.push_back(typeOf(el));
            return make(arena, IrExprTupleLit{std::move(elems), make(arena, std::move(type))});
        }
        case ExprKind::VariantLit: {
            std::vector<IrExpr> elems;
            for (const Expr& e : cast<ExprVariantLit>(expr).elements) elems.push_back(lowerKept(e));
            IrTypeVariant type;
            for (const IrExpr& el : elems) type.elements.push_back(typeOf(el));
            return make(arena, IrExprVariantLit{std::move(elems), make(arena, std::move(type))});
        }
        case ExprKind::TupleAccess: {
            const ExprTupleAccess& e = cast<ExprTupleAccess>(expr);
            IrExpr target = lowerExpr(e.target);
            IrType tt = typeOf(target);
            // Structural tuple `(a, b).0` -> positional access.
            if (const IrTypeTuple* t = irAs<IrTypeTuple>(tt); t && e.index >= 0 && (size_t)e.index < t->elements.size()) {
                IrExpr part = make(arena, IrExprTupleAccess{target, e.index, t->elements[(size_t)e.index]});
                // A pattern reads each part once: what the tuple owns moves to the part's binding.
                const IrExprVar* whole = as<IrExprVar>(target);
                const std::vector<bool>* taken = whole ? ownedTuples.get(whole->name) : nullptr;
                return taken && taken->at((size_t)e.index) ? call("__take", {part}, typeOf(part)) : part;
            }
            // Nominal tuple pack `__Tuple_<types>` -> numeric-named field read.
            if (const IrTypeNamed* n = irAs<IrTypeNamed>(tt)) {
                const StructType* st = table.lookupStruct(n->name);
                const StructField* field = st ? st->field(std::to_string(e.index)) : nullptr;
                return make(arena, IrExprMember{target, std::to_string(e.index), field ? field->type : IrTypes::any()});
            }
            return make(arena, IrExprTupleAccess{target, e.index, IrTypes::any()});
        }
        // A seal is a rule about decorator applications; what runs is the value it wraps.
        case ExprKind::Seal: return lowerExpr(cast<ExprSeal>(expr).value);
        case ExprKind::IfExpr: {
            const ExprIfExpr& e = cast<ExprIfExpr>(expr);
            IrExpr condition = lowerExpr(e.condition);
            IrExpr thenExpr = narrowing(e.condition, true, [&] { return lowerExpr(e.thenExpr); });
            IrExpr elseExpr = narrowing(e.condition, false, [&] { return lowerExpr(e.elseExpr); });
            // Branches that are different packs are the spec the resolver found the `if` expected to be.
            IrType spec = table.lookupBranchSpec(e);
            IrType type = spec ? spec : branchJoin(thenExpr, elseExpr);
            return make(arena, IrExprIfExpr{condition, numberAs(thenExpr, type), numberAs(elseExpr, type), type});
        }
        case ExprKind::CatchExpr: {
            const ExprCatchExpr& c = cast<ExprCatchExpr>(expr);
            IrExpr e = lowerExpr(c.expr);
            IrExpr f = lowerExpr(c.fallback);
            if (c.successOnly) {
                if (dropKind(typeOf(e)) == DropKind::Purge && !leavesPlace(e) && !choosesBorrow(c.expr)) {
                    e = call("__purge", {e}, IrTypes::unit());
                }
                return make(arena, IrExprCatchExpr{e, f, IrTypes::boolean(), true});
            }
            IrType type = irIs<IrTypeNothing>(typeOf(e)) ? typeOf(f) : typeOf(e);
            return make(arena, IrExprCatchExpr{e, numberAs(f, type), type});
        }
        // Runtime failure transport already propagates when uncaught.
        case ExprKind::TryPropagate: return lowerExpr(cast<ExprTryPropagate>(expr).expr);
        case ExprKind::Lambda: return lowerLambda(cast<ExprLambda>(expr));
        case ExprKind::Slice: {
            // `a[start:stop:step]` -> `a.slice(start, stop, step)`; null bounds use 0 / -1 / 1.
            const ExprSlice& e = cast<ExprSlice>(expr);
            IrExpr target = lowerExpr(e.target);
            IrExpr start = e.start ? lowerExpr(e.start) : IrExpr(make(arena, IrExprIntLiteral{0}));
            IrExpr stop = e.stop ? lowerExpr(e.stop) : IrExpr(make(arena, IrExprIntLiteral{-1}));
            IrExpr step = e.step ? lowerExpr(e.step) : IrExpr(make(arena, IrExprIntLiteral{1}));
            if (const auto* owner = irAs<IrTypeNamed>(typeOf(target))) {
                auto selected = table.lookupOperator(owner->name, "oper[:]", operandKeyOf(typeOf(start)), literalOperandOf(e.start));
                if (selected) {
                    auto symbol = typedOperator(*owner, *selected);
                    const auto* f = table.lookupFunction(symbol);
                    if (f && f->params.size() >= 3) {
                        auto member = instantiateMember(arena, table, *owner, *f);
                        std::vector<IrExpr> args{target, start, stop};
                        if (member.params.size() > 3) args.push_back(step);
                        for (const IrExpr& d : operatorDescriptorArgs(*owner, symbol, e.target, e.line)) args.push_back(d);
                        return call(symbol, std::move(args), member.returnType);
                    }
                }
                if (const auto* sig = table.lookupSpecMethod(owner->name, "oper[:]")) {
                    auto required = instantiateSpecMember(arena, table, *owner, *sig);
                    std::string slot = SpecMembers::viewMember(table, *owner, "oper[:]");
                    std::vector<IrExpr> args{start, stop};
                    if (required.paramTypes.size() > 2) args.push_back(step);
                    const std::string& spec = sig->owner.empty() ? owner->name : sig->owner;
                    for (const IrExpr& d : specDescriptorArgs(*owner, spec, "oper[:]", e.target, e.line)) args.push_back(d);
                    return make(arena, IrExprMethodCall{target, slot, std::move(args), required.returnType});
                }
            }
            return make(arena, IrExprMethodCall{target, "oper[:]", {start, stop, step}, IrTypes::any()});
        }
        // Macros are expanded before IR generation; a MetaInvoke here is a bug.
        case ExprKind::MetaInvoke: fail("MetaInvoke reached IR generation at line " + std::to_string(cast<ExprMetaInvoke>(expr).line));
    }
    AZORA_UNREACHABLE();
}

IrExpr IrGenerator::lowerArrayLiteral(const ExprArrayLiteral& expr) {
    if (expr.literalFactory) return lowerFactoryLiteral(expr, *expr.literalFactory);
    const IrTypeArray* target = expr.contextualType ? irAs<IrTypeArray>(resolveType(expr.contextualType)) : nullptr;
    TypeRef built = stripRef(builtRef);
    if (const TypeRefNullable* optional = as<TypeRefNullable>(built)) built = optional->inner;
    TypeRef held = elementRefOf(built);
    std::optional<RefKind> lent = target ? target->lent : std::nullopt;
    if (const TypeRefReference* declared = IrTypes::borrowOf(held)) lent = declared->kind;
    std::vector<IrExpr> elems;
    for (const Expr& value : expr.elements) {
        IrExpr lowered = expecting(held, [&] { return lent ? lowerExpr(value) : lowerKept(value); });
        elems.push_back(target ? coerceToFloat(lowered, target->element) : lowered);
    }
    IrType elemType = target ? target->element : elems.empty() ? IrTypes::any() : typeOf(elems.front());
    if (elems.empty()) {
        if (IrExpr described = describedElements(held)) {
            return call(Intrinsics::ARRAY_FILL, {make(arena, IrExprIntLiteral{0, IrTypes::intType()}), described},
                        make(arena, IrTypeArray{elemType, std::nullopt}));
        }
    }
    // A literal carries its compile-time element count as the array's size.
    int64_t size = (int64_t)elems.size();
    return make(arena, IrExprArrayLiteral{std::move(elems), make(arena, IrTypeArray{elemType, size, lent})});
}

IrExpr IrGenerator::lowerMapLit(const ExprMapLit& expr) {
    if (expr.literalFactory) return lowerEntriesFactoryLiteral(expr, *expr.literalFactory);
    const IrTypeMap* target = expr.contextualType ? irAs<IrTypeMap>(resolveType(expr.contextualType)) : nullptr;
    std::vector<std::pair<IrExpr, IrExpr>> entries;
    for (const auto& [key, value] : expr.entries) {
        IrExpr k = lowerKept(key);
        IrExpr v = lowerKept(value);
        entries.emplace_back(target ? coerceToFloat(k, target->key) : k, target ? coerceToFloat(v, target->value) : v);
    }
    IrType keyType = target ? target->key : entries.empty() ? IrTypes::any() : typeOf(entries.front().first);
    IrType valType = target ? target->value : entries.empty() ? IrTypes::any() : typeOf(entries.front().second);
    return make(arena, IrExprMapLit{std::move(entries), make(arena, IrTypeMap{keyType, valType})});
}

/** Whether moving a [type] out of its place empties the place; any other value is only read from it. */
bool IrGenerator::movedOut(const IrType& type) {
    switch (type.kind()) {
        case IrTypeKind::Named:
        case IrTypeKind::Pointer:
        case IrTypeKind::Nullable:
        case IrTypeKind::Array:
        case IrTypeKind::Function: return true;
        case IrTypeKind::Tuple: return hasOwner(type);
        default: return false;
    }
}

/**
 * [args], given to a call, with each place holding a value of a `Copy` type
 * parameter marked (OwnershipOp::COPY): whoever is given one and keeps it gets
 * a copy, which only the ownership pass can tell. None when there is no such.
 */
std::optional<std::vector<Expr>> IrGenerator::copiedArguments(const std::vector<Expr>& args) {
    std::vector<Expr> marked;
    bool any = false;
    for (const Expr& arg : args) {
        marked.push_back(copiedArgument(arg));
        any = any || !same(marked.back(), arg);
    }
    if (!any) return std::nullopt;
    return marked;
}

/** One of those: of a choice, each side that is such a place. */
Expr IrGenerator::copiedArgument(const Expr& arg) {
    switch (arg.kind()) {
        case ExprKind::NamedArg:
        case ExprKind::Grouping: {
            const Expr& held = is<ExprNamedArg>(arg) ? cast<ExprNamedArg>(arg).value : cast<ExprGrouping>(arg).expr;
            Expr marked = copiedArgument(held);
            if (same(marked, held)) return arg;
            if (const ExprGrouping* grouping = as<ExprGrouping>(arg)) {
                ExprGrouping c = *grouping;
                c.expr = marked;
                return make(arena, std::move(c));
            }
            ExprNamedArg c = cast<ExprNamedArg>(arg);
            c.value = marked;
            return make(arena, std::move(c));
        }
        case ExprKind::IfExpr: {
            ExprIfExpr c = cast<ExprIfExpr>(arg);
            Expr thenExpr = copiedArgument(c.thenExpr);
            Expr elseExpr = copiedArgument(c.elseExpr);
            if (same(thenExpr, c.thenExpr) && same(elseExpr, c.elseExpr)) return arg;
            c.thenExpr = thenExpr;
            c.elseExpr = elseExpr;
            return make(arena, std::move(c));
        }
        case ExprKind::Identifier:
        case ExprKind::Member:
        case ExprKind::Index:
        case ExprKind::Deref:
        case ExprKind::TupleAccess:
            break;
        case ExprKind::Call:
        case ExprKind::MethodCall:
            if (!lendsResult(arg)) return arg;
            break;
        default:
            return arg;
    }
    const TypeRefNamed* param = as<TypeRefNamed>(stripRef(declaredRefOf(arg)));
    const OrderedSet<std::string>* bounds = param && param->args.empty() && witnessSources.contains(param->name) ? witnessBounds.get(param->name) : nullptr;
    if (!bounds || !bounds->contains(Witnesses::CLONE)) return arg;
    int32_t line = lineOf(arg);
    return make(arena, ExprIsolated{arg, line, 0, 0, OwnershipOp::COPY});
}

/** [expr], a part of a literal or a value stored: what it holds, it keeps. */
IrExpr IrGenerator::lowerKept(const Expr& expr) { return lowerExpr(copiedArgument(expr)); }

IrExpr IrGenerator::lowerIsolated(const ExprIsolated& expr) {
    // `take opt.require()` - the primitive that moves a value out of an optional, emptying it.
    const ExprMethodCall* unwrapped = as<ExprMethodCall>(expr.value);
    if (expr.op == OwnershipOp::TAKE && unwrapped && unwrapped->name == "require" && unwrapped->args.empty()) {
        IrExpr optional = lowerUnwrapReceiver(unwrapped->target);
        if (irIs<IrTypeNullable>(typeOf(optional))) {
            IrExpr taken = takenFromOptional(unwrapped->target, optional);
            return call("__take", {taken}, typeOf(taken));
        }
    }
    // `take x` where a test proved `x` non-null moves the value out of the optional.
    if (expr.op == OwnershipOp::TAKE) {
        if (const ExprIdentifier* id = as<ExprIdentifier>(expr.value)) {
            if (const VariableSymbol* binding = narrowedBinding(id->name)) {
                IrExpr taken = takenFromOptional(expr.value, var(resolveName(id->name), binding->type));
                return call("__take", {taken}, typeOf(taken));
            }
        }
    }
    IrExpr value = lowerExpr(expr.value);
    if (expr.op == OwnershipOp::COPY) {
        std::optional<std::string> param = witnessParamOf(expr.value);
        if (!param || !irIs<IrTypeAny>(typeOf(value))) return value;
        witnessDispatchers.add("__witness_clone");
        return call(OwnershipCleanup::WITNESS_COPY, {*witnessSources.get(*param), value}, typeOf(value));
    }
    // Any other ownership operation moves or borrows; none duplicates.
    IrType t = typeOf(value);
    // `take q.*` empties the block's first place, as `take q[0]` does, so what frees the block finds nothing there.
    const IrExprCall* behind = as<IrExprCall>(value);
    if (expr.op == OwnershipOp::TAKE && behind && behind->name == "__deref") {
        value = make(arena, IrExprIndex{behind->args.front(), make(arena, IrExprIntLiteral{0}), t});
    }
    if (expr.op == OwnershipOp::TAKE && (movedOut(t) || irIs<IrTypeAny>(t))) {
        return call("__take", {value}, t);
    }
    return value;
}

IrExpr IrGenerator::lowerIndex(const ExprIndex& expr) {
    // `p.*[i]` on a `T*` reads the i-th slot of the buffer: the pointer is indexed directly.
    Expr bufferTarget = bufferPointerTarget(expr.target);
    IrExpr target = lowerExpr(bufferTarget ? bufferTarget : expr.target);
    IrType tt = typeOf(target);
    // `v[i]` - a lane of a SIMD vector.
    if (irIs<IrTypeVector>(tt)) return vectorLane(target, lowerExpr(expr.index));
    // User-defined index operator (`oper[]`) on a struct -> Type_index(self, i).
    if (const IrTypeNamed* n = irAs<IrTypeNamed>(tt)) {
        IrExpr selectedIndex;
        auto mangled = table.lookupMethod(n->name, "oper[]");
        if (!mangled && SpecMembers::overloaded(table, n->name, "oper[]")) {
            selectedIndex = lowerExpr(expr.index);
            mangled = table.lookupOperator(n->name, "oper[]", operandKeyOf(typeOf(selectedIndex)), literalOperandOf(expr.index));
        }
        if (mangled) {
            mangled = typedOperator(*n, *mangled);
            const FunctionSymbol* f = table.lookupFunction(*mangled);
            if (!f) failWith(FailureKind::NullPointer, "");
            FunctionSymbol func = instantiateMember(arena, table, *n, *f);
            IrExpr index = selectedIndex ? selectedIndex : lowerExpr(expr.index);
            if (func.params.size() > 1) {
                const IrType& bound = func.params[1].second;
                index = seenAsBound(coerceToFloat(index, bound), f->params[1].second, bound);
            }
            std::vector<IrExpr> args{target, index};
            for (const IrExpr& d : operatorDescriptorArgs(*n, *mangled, expr.target, expr.line)) args.push_back(d);
            return call(*mangled, std::move(args), func.returnType);
        }
        // A spec's own `oper[]` is one of its members, dispatched on the value like any other.
        if (const SpecMethodSig* sig = table.lookupSpecMethod(n->name, "oper[]")) {
            SpecMethodSig required = instantiateSpecMember(arena, table, *n, *sig);
            IrExpr index = givenToSpec(expr.index, *sig, required, 0);
            return make(arena, IrExprMethodCall{target, SpecMembers::viewMember(table, *n, "oper[]"), {index}, required.returnType});
        }
    }
    IrExpr index = lowerExpr(expr.index);
    IrType elemType = IrTypes::any();
    if (const IrTypeArray* a = irAs<IrTypeArray>(tt)) elemType = a->element;
    else if (const IrTypeSet* s = irAs<IrTypeSet>(tt)) elemType = s->element;
    else if (const IrTypeMap* m = irAs<IrTypeMap>(tt)) elemType = m->value;
    else if (const IrTypePointer* p = irAs<IrTypePointer>(tt)) elemType = p->inner;
    else if (irIs<IrTypeString>(tt)) elemType = IrTypes::charType();
    return make(arena, IrExprIndex{target, index, elemType});
}

IrExpr IrGenerator::lowerMember(const ExprMember& expr) {
    if (expr.typedCopy) {
        ExprMember typed = expr;
        typed.name = *expr.typedCopy;
        typed.typedCopy = std::nullopt;
        return lowerMember(typed);
    }
    auto bounded = [&](const std::string& param, const char* need) {
        const OrderedSet<std::string>* b = witnessBounds.get(param);
        return b && b->contains(need);
    };
    auto descriptorFor = [&](const std::string& param) -> IrExpr {
        const IrExpr* source = witnessSources.get(param);
        if (!source) failWith(FailureKind::NoSuchElement, "Key " + param + " is missing in the map.");
        return *source;
    };
    // `Step`'s unit, for a value of a type parameter bounded by it.
    if (expr.name == "unit") {
        std::optional<std::string> param = witnessParamOf(expr.target);
        if (param && bounded(*param, Witnesses::STEP)) {
            IrExpr source = descriptorFor(*param);
            return witnessCall("__witness_step_unit", {source, lowerExpr(expr.target)}, IrTypes::any());
        }
    }
    // `Hash`'s member on a value of a type parameter bounded by it hashes as the concrete type.
    if (expr.name == "hash") {
        std::optional<std::string> param = witnessParamOf(expr.target);
        if (param && bounded(*param, Witnesses::HASH)) {
            IrExpr source = descriptorFor(*param);
            return witnessCall("__witness_hash", {source, lowerExpr(expr.target)}, IrTypes::ulongType());
        }
    }
    // Slot no-payload construction: SlotName.Variant (no parens).
    if (const ExprIdentifier* id = as<ExprIdentifier>(expr.target)) {
        if (const SlotVariants* variants = table.lookupSlot(id->name)) {
            for (const auto& [variant, payload] : *variants) {
                if (variant == expr.name && payload.empty()) {
                    return make(arena, IrExprStructCtor{id->name, {"__tag"}, {make(arena, IrExprStringLiteral{expr.name})}, named(id->name)});
                }
            }
        }
        // Enum variants retain their nominal identity in IR.
        if (table.lookupEnum(id->name)) return irEnumLiteral(arena, id->name, expr.name);
        if (table.lookupFail(id->name)) return irEnumLiteral(arena, id->name, expr.name);
    }
    return lowerMemberOf(expr, lowerExpr(expr.target));
}

// Keep the receiver in one borrowed parameter. The guard precedes both the
// unwrap and the ordinary member read, even when the receiver is a call.
IrExpr IrGenerator::lowerSafeMember(const ExprSafeMember& expr) {
    IrExpr target = lowerExpr(expr.target);
    IrType given = typeOf(target);
    std::string key = typeKey(given) + "." + expr.name;
    if (const auto* f = safeMembers.get(key)) return call(f->name, {target}, f->returnType);
    IrExpr value = var("value", given);
    std::vector<IrStmt> body;
    if (const auto* optional = irAs<IrTypeNullable>(given)) {
        IrExpr none = var("__null", IrTypes::any());
        IrExpr absent = make(arena, IrExprBinary{value, IrBinaryOp::EQ, none, IrTypes::boolean()});
        body.push_back(make(arena, IrStmtIf{absent, {make(arena, IrStmtReturn{none})}, std::nullopt}));
        value = make(arena, IrExprNumCast{value, optional->inner});
    }
    IrExpr read;
    if ((expr.name == "isEmpty" || expr.name == "isNotEmpty") && (irIs<IrTypeArray>(typeOf(value)) || irIs<IrTypeString>(typeOf(value)))) {
        IrExpr size = make(arena, IrExprMember{value, "size", IrTypes::intType()});
        read = make(arena, IrExprBinary{size, expr.name == "isEmpty" ? IrBinaryOp::EQ : IrBinaryOp::NEQ,
                                       make(arena, IrExprIntLiteral{0}), IrTypes::boolean()});
    } else {
        read = lowerMemberOf(ExprMember{expr.target, expr.name, expr.line, expr.column, expr.length}, value);
    }
    IrType result = typeOf(read);
    if (!irIs<IrTypeNullable>(result)) result = make(arena, IrTypeNullable{result});
    body.push_back(make(arena, IrStmtReturn{read}));
    std::string name = "__safe_member_" + std::to_string(safeMembers.size());
    IrFunction f{name, {{"value", given}}, result, std::move(body)};
    f.refParams.add(0);
    const IrType& inner = irCast<IrTypeNullable>(result).inner;
    if (is<IrExprMember>(read) && table.castLends(inner)) {
        FunctionSymbol symbol;
        symbol.name = name;
        symbol.params = {{"value", given}};
        symbol.sharedParams.add(0);
        symbol.paramNames = {"value"};
        symbol.paramTypeRefs = {make(arena, TypeRefReference{RefKind::BORROWED, typeRefOf(arena, given)})};
        symbol.returnType = result;
        symbol.returnTypeRef = make(arena, TypeRefNullable{make(arena, TypeRefReference{RefKind::BORROWED, typeRefOf(arena, inner)})});
        table.defineFunction(std::move(symbol));
    }
    safeMembers.set(key, std::move(f));
    return call(name, {target}, result);
}

IrExpr IrGenerator::lowerMemberOf(const ExprMember& expr, const IrExpr& receiver) {
    IrExpr target = autoDerefMemberTarget(receiver, expr.name, false);
    IrType tt2 = typeOf(target);
    if (const IrTypeNamed* n = irAs<IrTypeNamed>(tt2)) {
        if (expr.name == "name" && hasEnumName(table, *n)) return make(arena, IrExprEnumToString{target});
        if (expr.name == "value") {
            if (const EnumValues* values = table.lookupEnumValues(n->name)) return enumCaseValue(target, *values);
        }
    }
    // A SIMD vector's lanes, and the properties std.simd declares.
    if (irIs<IrTypeVector>(tt2)) {
        if (IrExpr lowered = lowerVectorMember(target, expr.name)) return lowered;
    }
    // ...and hashes part by part, by each part's own `hash`; an optional hashes as what it holds.
    if (expr.name == "hash" && (isStructural(tt2) || irIs<IrTypeNullable>(tt2))) return structuralCall(StructuralKind::HASH, tt2, {target}, IrTypes::ulongType());
    std::optional<int32_t> position = toIntOrNull(expr.name, 10);
    if (const IrTypeTuple* t = irAs<IrTypeTuple>(tt2); t && position && *position >= 0 && (size_t)*position < t->elements.size()) {
        return make(arena, IrExprTupleAccess{target, *position, t->elements[(size_t)*position]});
    }
    // `5.seconds` - a member declared on a primitive by an `impl Int`: the function, called with the value.
    if (!irIs<IrTypeNamed>(tt2)) {
        if (std::optional<std::string> owner = primitiveOwnerName(tt2)) {
            if (std::optional<std::string> mangled = table.lookupMethod(*owner, expr.name)) {
                const FunctionSymbol* f = table.lookupFunction(*mangled);
                if (!f) failWith(FailureKind::NullPointer, "");
                return call(*mangled, {target}, f->returnType);
            }
        }
    }
    if (const IrTypeNamed* n = irAs<IrTypeNamed>(tt2)) {
        // Concrete pack fields win over property-style callbacks.
        const StructType* owner = table.lookupStruct(n->name);
        const StructField* field = owner ? owner->field(expr.name) : nullptr;
        if (field) {
            // A field declared as a type parameter resolves to `Any`; the referring type still carries the argument.
            return make(arena, IrExprMember{target, expr.name, instantiateField(arena, *owner, *n, *field)});
        }
        // A computed property (prop): `Type_name` zero-arg method.
        if (std::optional<std::string> mangled = table.lookupMethod(n->name, expr.name)) {
            const FunctionSymbol* func = table.lookupFunction(*mangled);
            if (func && func->params.size() == 1 && func->memberCallStyle != MemberCallStyle::METHOD) {
                // A generic prop reads its owner's concrete arguments, and a
                // bound of its own on them (`prop &.reversed: Range<T> where T:
                // Clone`) is described the way a method's is.
                FunctionSymbol typed = instantiateMember(arena, table, *n, *func);
                std::vector<IrExpr> args{target};
                for (const IrExpr& d : memberDescriptorArgs(*n, expr.name, expr.target, expr.line)) args.push_back(d);
                return call(*mangled, std::move(args), typed.returnType);
            }
        }
        // A property required by a spec: the backend dispatches it; carry the spec's declared type.
        if (const IrType* specProp = table.lookupSpecProp(n->name, expr.name)) {
            IrType typed = *specProp;
            if (const SpecMethodSig* sig = table.lookupSpecMethod(n->name, expr.name)) {
                typed = instantiateSpecMember(arena, table, *n, *sig).returnType;
                const std::string& owner = sig->owner.empty() ? n->name : sig->owner;
                auto args = specDescriptorArgs(*n, owner, expr.name, expr.target, expr.line);
                if (!args.empty()) return make(arena, IrExprMethodCall{target, SpecMembers::viewMember(table, *n, expr.name), std::move(args), typed});
            }
            return make(arena, IrExprMember{target, SpecMembers::viewMember(table, *n, expr.name), typed});
        }
    }
    // A member declared in an `impl` on an aggregate builtin lowers to a call.
    if (std::optional<std::string> mangled = aggregateMemberSymbol(typeOf(target), expr.name)) {
        const FunctionSymbol* f = table.lookupFunction(*mangled);
        return call(*mangled, {target}, f ? f->returnType : IrTypes::any());
    }
    // A type-scoped constant (`impl Array { bridge fin size }`) is typed by its declaration.
    IrType targetType = typeOf(target);
    std::optional<std::string> typeOwner;
    if (const IrTypeNamed* n = irAs<IrTypeNamed>(targetType)) typeOwner = n->name;
    else if (irIs<IrTypeArray>(targetType)) typeOwner = "Array";
    else if (irIs<IrTypeMap>(targetType)) typeOwner = "Map";
    else if (irIs<IrTypeSet>(targetType)) typeOwner = "Set";
    else if (const IrTypeTuple* t = irAs<IrTypeTuple>(targetType)) {
        std::vector<TypeRef> shape;
        for (const IrType& e : t->elements) shape.push_back(typeRefOf(arena, e));
        typeOwner = VariadicMonomorphizer::tupleMemberOwner(shape);
    }
    const FunctionSymbol* typeStatic = typeOwner ? table.lookupTypeStatic(*typeOwner, expr.name) : nullptr;
    IrType memberType;
    if (typeStatic) {
        memberType = typeStatic->returnType;
    } else if ((expr.name == "length" || expr.name == "size") &&
               (irIs<IrTypeArray>(targetType) || irIs<IrTypeMap>(targetType) || irIs<IrTypeSet>(targetType) || irIs<IrTypeString>(targetType))) {
        memberType = IrTypes::intType();
    } else if (expr.name == "data" && irIs<IrTypeArray>(tt2)) {
        memberType = make(arena, IrTypePointer{irCast<IrTypeArray>(tt2).element, false});
    } else if (expr.name == "hash" && !irIs<IrTypeNamed>(targetType)) {
        // `Hash`'s member answers a ULong whatever it is read on.
        memberType = IrTypes::ulongType();
    } else {
        memberType = IrTypes::any();
        if (const IrTypeNamed* n = irAs<IrTypeNamed>(targetType)) {
            if (const StructType* st = table.lookupStruct(n->name)) {
                if (const StructField* f = st->field(expr.name)) memberType = f->type;
            }
        }
    }
    return make(arena, IrExprMember{target, expr.name, memberType});
}

IrExpr IrGenerator::lowerMethodCall(const ExprMethodCall& expr) {
    auto bounded = [&](const std::string& param, const char* need) {
        const OrderedSet<std::string>* b = witnessBounds.get(param);
        return b && b->contains(need);
    };
    auto descriptorFor = [&](const std::string& param) -> IrExpr {
        const IrExpr* source = witnessSources.get(param);
        if (!source) failWith(FailureKind::NoSuchElement, "Key " + param + " is missing in the map.");
        return *source;
    };
    if (expr.typedCopy) {
        ExprMethodCall typed = expr;
        typed.name = *expr.typedCopy;
        typed.typeArgs.clear();
        typed.typedCopy = std::nullopt;
        typed.boundResult = TypeRef{};
        return lowerMethodCall(typed);
    }
    if (std::optional<std::vector<Expr>> marked = copiedArguments(expr.args)) {
        ExprMethodCall copying = expr;
        copying.args = std::move(*marked);
        return lowerMethodCall(copying);
    }
    // `Step`'s moves, for a value of a type parameter bounded by it.
    std::optional<std::pair<std::string, IrType>> stepMove;
    if (expr.name == "offset") stepMove = {{"__witness_step_offset", make(arena, IrTypeNullable{IrTypes::any()})}};
    else if (expr.name == "reaches") stepMove = {{"__witness_step_reaches", IrTypes::boolean()}};
    else if (expr.name == "moved") stepMove = {{"__witness_step_moved", IrTypes::any()}};
    if (stepMove && expr.args.size() == 2) {
        std::optional<std::string> param = witnessParamOf(expr.target);
        if (param && bounded(*param, Witnesses::STEP)) {
            IrExpr count = lowerExpr(expr.args[1]);
            if (!irEquals(typeOf(count), IrTypes::longType())) count = make(arena, IrExprNumCast{count, IrTypes::longType()});
            IrExpr source = descriptorFor(*param);
            IrExpr target = lowerExpr(expr.target);
            IrExpr step = lowerExpr(expr.args[0]);
            return witnessCall(stepMove->first, {source, target, step, count}, stepMove->second);
        }
    }
    // `x.clone()` with no written member - the compiler-provided `Clone` default is an independent deep copy.
    if (expr.name == "clone" && expr.args.empty()) {
        std::optional<std::string> param = witnessParamOf(expr.target);
        if (param && bounded(*param, Witnesses::CLONE)) {
            IrExpr value = lowerExpr(expr.target);
            return witnessCall("__witness_clone", {descriptorFor(*param), value}, typeOf(value));
        }
        IrExpr target = lowerExpr(expr.target);
        // An array of such values, which only the type itself can copy.
        std::optional<std::string> element = elementParamOf(expr.target);
        const IrTypeArray* erasedArray = irAs<IrTypeArray>(typeOf(target));
        if (element && erasedArray && irIs<IrTypeAny>(erasedArray->element) && bounded(*element, Witnesses::CLONE)) {
            witnessDispatchers.add("__witness_clone");
            return witnessCall("__witness_clone_all", {descriptorFor(*element), target}, typeOf(target));
        }
        // A pack registers its conformance under its name, a primitive under its own spelling,
        // an aggregate builtin under its type constructor.
        IrType t = typeOf(target);
        std::string name;
        if (const IrTypeNamed* n = irAs<IrTypeNamed>(t)) name = n->name;
        else if (irIs<IrTypeArray>(t)) name = "Array";
        else if (irIs<IrTypeMap>(t)) name = "Map";
        else if (irIs<IrTypeSet>(t)) name = "Set";
        else if (irIs<IrTypeTuple>(t)) name = "Tuple";
        else name = toString(t);
        // A value of a spec that extends `Clone` is copied as the pack it is.
        bool conforms = table.conformsTo(name, "Clone") || (!irIs<IrTypeNamed>(t) && table.isClonable(t)) || table.extendsClone(name);
        if (!table.lookupMethod(name, "clone") && conforms) return call("__isolated", {target}, t);
    }
    // `opt.require()` / `opt.take()` - a change of type, not of representation.
    if ((expr.name == "require" || expr.name == "take") && expr.args.empty()) {
        IrExpr target = lowerUnwrapReceiver(expr.target);
        if (const IrTypeNullable* n = irAs<IrTypeNullable>(typeOf(target))) {
            // The shorthand moves as well as reads, so it owes the optional the same emptying.
            if (expr.name == "take") return takenFromOptional(expr.target, target);
            return make(arena, IrExprNumCast{target, n->inner});
        }
    }
    // Slot construction: SlotName.Variant(args).
    if (const ExprIdentifier* id = as<ExprIdentifier>(expr.target)) {
        if (table.lookupSlot(id->name)) {
            // The type the resolver found for it: `Maybe<Int>` for `Maybe.Some(3)`.
            IrType type = expr.boundResult ? resolveType(expr.boundResult) : named(id->name);
            // An unsuffixed literal takes its payload's width, as the resolver typed it.
            std::vector<IrType> payloads = payloadsOf(type, expr.name);
            std::vector<IrExpr> args;
            for (size_t i = 0; i < expr.args.size(); i++) {
                IrExpr value = lowerExpr(expr.args[i]);
                args.push_back(i < payloads.size() ? asPayload(value, payloads[i]) : value);
            }
            std::vector<std::string> fieldNames{"__tag"};
            for (size_t i = 0; i < args.size(); i++) fieldNames.push_back("__" + std::to_string(i));
            std::vector<IrExpr> allArgs{make(arena, IrExprStringLiteral{expr.name})};
            allArgs.insert(allArgs.end(), args.begin(), args.end());
            return make(arena, IrExprStructCtor{id->name, std::move(fieldNames), std::move(allArgs), type});
        }
    }
    IrExpr target = autoDerefMemberTarget(lowerExpr(expr.target), expr.name, true);
    IrType tt = typeOf(target);
    // A member std.simd declares, which the backends supply.
    if (irIs<IrTypeVector>(tt)) {
        if (IrExpr lowered = lowerVectorMethod(target, expr.name, expr.args)) return lowered;
    }
    // User method on a struct: obj.method(args) -> Type_method(obj, args).
    if (const IrTypeNamed* n = irAs<IrTypeNamed>(tt)) {
        if (std::optional<std::string> mangled = table.lookupMethod(n->name, expr.name)) {
            const FunctionSymbol* f = table.lookupFunction(*mangled);
            if (!f) failWith(FailureKind::NullPointer, "");
            FunctionSymbol func = instantiateMember(arena, table, *n, *f);
            if (func.memberCallStyle == MemberCallStyle::PROPERTY) fail("property '" + expr.name + "' must be accessed without parentheses");
            std::vector<IrExpr> args{target};
            for (const IrExpr& a : lowerMethodArguments(expr.args, func, *mangled, [&] { return declaredDrops(expr.target, n->name); })) args.push_back(a);
            for (const IrExpr& d : memberDescriptorArgs(*n, expr.name, expr.target, expr.line)) args.push_back(d);
            return call(*mangled, std::move(args), expr.boundResult ? resolveType(expr.boundResult) : func.returnType);
        }
        const StructType* st = table.lookupStruct(n->name);
        const StructField* field = st ? st->field(expr.name) : nullptr;
        const IrType fieldType = field ? instantiateField(arena, *st, *n, *field) : IrType{};
        if (const IrTypeFunction* callableField = irAs<IrTypeFunction>(fieldType)) {
            IrExpr member = make(arena, IrExprMember{target, expr.name, fieldType});
            std::vector<IrExpr> args;
            for (const Expr& a : expr.args) args.push_back(lowerExpr(a));
            for (const IrExpr& c : contextualArguments(*callableField, (int32_t)expr.args.size())) args.push_back(c);
            return call("", std::move(args), callableField->ret, member);
        }
    }
    if (!irIs<IrTypeNamed>(tt)) {
        std::optional<std::string> mangled;
        if (const IrTypeTuple* t = irAs<IrTypeTuple>(tt)) {
            std::vector<TypeRef> shape;
            for (const IrType& e : t->elements) shape.push_back(typeRefOf(arena, e));
            mangled = table.lookupMethod(VariadicMonomorphizer::tupleMemberOwner(shape), expr.name);
        }
        if (!mangled) mangled = table.lookupMethod(toString(tt), expr.name);
        if (mangled) {
            const FunctionSymbol* func = table.lookupFunction(*mangled);
            if (!func) failWith(FailureKind::NullPointer, "");
            std::vector<IrExpr> args{target};
            for (const IrExpr& a : lowerMethodArguments(expr.args, *func, *mangled, [] { return OrderedMap<std::string, IrExpr>{}; })) args.push_back(a);
            return call(*mangled, std::move(args), expr.boundResult ? resolveType(expr.boundResult) : func->returnType);
        }
    }
    if (irIs<IrTypeAny>(tt)) {
        const auto* param = as<TypeRefNamed>(stripRef(declaredRefOf(expr.target)));
        const auto* bounds = param ? requirements.get(param->name) : nullptr;
        const auto* descriptor = param ? dropSources.get(param->name) : nullptr;
        if (bounds && descriptor) {
            for (const auto& spec : *bounds) {
                const auto* sig = table.lookupSpecMethod(spec, expr.name);
                if (!sig || sig->isProperty || sig->paramTypes.size() != expr.args.size()) continue;
                std::string name = "__witness_member_" + spec + "_" + expr.name;
                requiredMembers[name] = {spec, expr.name};
                std::vector<IrExpr> args{*descriptor, target};
                for (const Expr& argument : expr.args) args.push_back(lowerExpr(argument));
                return witnessCall(name, args, sig->returnType);
            }
        }
    }
    // Call on a spec-typed value: kept as a `MethodCall` for dynamic dispatch, typed from the spec signature.
    if (const IrTypeNamed* n = irAs<IrTypeNamed>(tt)) {
        if (const SpecMethodSig* found = table.lookupSpecMethod(n->name, expr.name)) {
            SpecMethodSig sig = instantiateSpecMember(arena, table, *n, *found);
            if (!sig.isProperty) {
                std::vector<IrExpr> args;
                for (size_t i = 0; i < expr.args.size(); i++) args.push_back(givenToSpec(expr.args[i], *found, sig, i));
                for (const IrExpr& d : specDescriptorArgs(*n, sig.owner.empty() ? n->name : sig.owner, expr.name, expr.target, expr.line)) args.push_back(d);
                IrType result = expr.boundResult ? resolveType(expr.boundResult) : sig.returnType;
                return make(arena, IrExprMethodCall{target, SpecMembers::viewMember(table, *n, expr.name), std::move(args), result});
            }
        }
    }
    // `2.scale(7)` - the receiver call: parameters first, receivers after.
    if (const VariableSymbol* v = table.lookupVariable(expr.name)) {
        const IrTypeFunction* receiverCallable = irAs<IrTypeFunction>(v->type);
        if (receiverCallable && receiverCallable->receivers.size() == 1) {
            std::vector<IrExpr> args;
            for (const Expr& a : expr.args) args.push_back(lowerExpr(a));
            args.push_back(target);
            return call("", std::move(args), receiverCallable->ret, var(resolveName(expr.name), v->type));
        }
    }
    // Universal infix (`a to b`) -> call the generic free function.
    if (std::optional<std::string> infixMangled = table.lookupUniversalInfix(expr.name)) {
        const FunctionSymbol* func = table.lookupFunction(*infixMangled);
        if (!func) failWith(FailureKind::NullPointer, "");
        std::vector<IrExpr> args{target};
        for (const Expr& a : expr.args) args.push_back(lowerExpr(a));
        return call(*infixMangled, std::move(args), func->returnType);
    }
    const IrTypeArray* array = irAs<IrTypeArray>(typeOf(target));
    // `pages.add(.(…))` builds what the array was declared to hold.
    TypeRef held = array ? elementRefOf(declaredRefOf(expr.target)) : TypeRef{};
    std::vector<IrExpr> args;
    for (const Expr& a : expr.args) args.push_back(expecting(held, [&] { return lowerExpr(a); }));
    // What a collection is given is held as its element: `reals.add(1)` adds 1.0.
    const IrTypeSet* set = irAs<IrTypeSet>(typeOf(target));
    if (IrType element = array ? array->element : set ? set->element : IrType{}; element && !args.empty()) {
        bool given = expr.name == "add" || expr.name == "insert" || expr.name == "contains" || expr.name == "indexOf" || (set && expr.name == "remove");
        if (given) args.back() = coerceToFloat(args.back(), element);
    }
    // Elements that their bits do not tell apart are compared by their own `==`.
    if (array && args.size() == 1 && (expr.name == "contains" || expr.name == "indexOf") && comparedApart(array->element, held)) {
        IrExpr one = irIs<IrTypeNullable>(array->element) ? intoNullable(args[0], array->element) : args[0];
        std::vector<IrExpr> given{target, one};
        if (heldErased(array->element)) given.push_back(*dropSources.get(*describedParam(held)));
        IrExpr at = structuralCall(StructuralKind::FIND, typeOf(target), given, IrTypes::intType());
        if (expr.name == "indexOf") return at;
        return make(arena, IrExprBinary{at, IrBinaryOp::GTE, make(arena, IrExprIntLiteral{0, IrTypes::intType()}), IrTypes::boolean()});
    }
    return make(arena, IrExprMethodCall{target, expr.name, std::move(args), builtinMethodReturnType(typeOf(target), expr.name)});
}

/** [expr] as `"${…}"` writes it: through its witness when it is of a parameter bounded by `Display`, which shows it as its own type would. */
IrExpr IrGenerator::writtenOut(const Expr& expr) {
    std::optional<std::string> param = witnessParamOf(expr);
    const OrderedSet<std::string>* bounds = param ? witnessBounds.get(*param) : nullptr;
    if (!bounds || !bounds->contains(Witnesses::DISPLAY)) return rendered(lowerExpr(expr));
    const IrExpr* source = witnessSources.get(*param);
    if (!source) failWith(FailureKind::NoSuchElement, "Key " + *param + " is missing in the map.");
    IrExpr descriptor = *source;
    return witnessCall("__witness_display", {descriptor, lowerExpr(expr)}, IrTypes::string());
}

IrExpr IrGenerator::lowerStringTemplate(const ExprStringTemplate& expr) {
    std::vector<IrTemplatePart> parts;
    for (const StringTemplatePart& p : expr.parts) {
        if (p.isLiteral) {
            parts.push_back(irLiteralPart(p.text));
            continue;
        }
        parts.push_back(irExprPart(writtenOut(p.expr)));
    }
    return make(arena, IrExprStringTemplate{std::move(parts)});
}

IrExpr IrGenerator::lowerLambda(const ExprLambda& expr) {
    IrType callableType = table.lookupLambdaType(expr);
    if (!callableType) {
        IrTypeFunction f;
        for (const Param& p : expr.params) f.params.push_back(resolveType(p.type));
        f.ret = IrTypes::unit();
        f.variadic = expr.variadic;
        for (const Param& r : expr.receivers) f.receivers.push_back(resolveType(r.type));
        for (size_t i = 0; i < expr.params.size() + expr.receivers.size(); i++) {
            const Param& p = i < expr.params.size() ? expr.params[i] : expr.receivers[i - expr.params.size()];
            if (p.modifier == ParamModifier::EXCLUSIVE) f.exclusive.add((int32_t)i);
            if (p.modifier == ParamModifier::SHARED) f.shared.add((int32_t)i);
        }
        f.kind = expr.kind;
        callableType = make(arena, std::move(f));
    }
    const IrTypeFunction& fn = irCast<IrTypeFunction>(callableType);
    // Clone capture is an operation, not a bitwise environment copy: lowered in the creation scope.
    OrderedMap<std::string, IrExpr> captureInitializers;
    for (const Capture& capture : expr.captures) {
        const VariableSymbol* source = table.lookupVariable(capture.source);
        if (!source) continue;
        IrExpr value = var(resolveName(capture.source), source->type);
        IrType t = source->type;
        IrExpr initializer;
        switch (capture.mode) {
            case CaptureMode::CLONE: {
                ExprMethodCall m;
                m.target = make(arena, ExprIdentifier{capture.source, capture.line, capture.column});
                m.name = "clone";
                m.line = capture.line;
                m.column = capture.column;
                initializer = lowerExpr(make(arena, std::move(m)));
                break;
            }
            case CaptureMode::MOVE:
                if (movedOut(t)) {
                    initializer = call("__take", {value}, t);
                }
                break;
            case CaptureMode::COPY: {
                const IrTypeNullable* optional = irAs<IrTypeNullable>(t);
                bool copies = irIs<IrTypeFunction>(optional ? optional->inner : t) || (irIs<IrTypeTuple>(t) && copiedByValue(t));
                if (const IrTypeNamed* n = irAs<IrTypeNamed>(t)) {
                    const StructType* st = table.lookupStruct(n->name);
                    copies = st && !st->isBridge;
                }
                if (copies) initializer = call("__isolated", {value}, t);
                break;
            }
            default:
                break;
        }
        if (initializer) captureInitializers.set(resolveName(capture.source), initializer);
    }
    table.pushScope();
    pushNameScope();
    // An alias is a real lambda-local binding backed by the captured source.
    for (const Capture& capture : expr.captures) {
        const VariableSymbol* source = table.lookupVariable(capture.source);
        if (!source) continue;
        std::string sourceIrName = resolveName(capture.source);
        nameScopes.back().set(capture.name, sourceIrName);
        bool valueMutable = capture.mode == CaptureMode::SHARED ? false : capture.mode == CaptureMode::MUTABLE ? source->valueMutable : true;
        bool nameMutable = capture.mode == CaptureMode::SHARED ? false : capture.mode == CaptureMode::MUTABLE ? source->mutable_ : true;
        VariableSymbol alias;
        alias.name = capture.name;
        alias.type = source->type;
        alias.mutable_ = nameMutable;
        alias.valueMutable = valueMutable;
        table.defineVariable(alias);
    }
    // `{ body }` carries the parser's implicit `it`; with no ordinary parameter it stands for nothing.
    auto anyRef = [&] {
        TypeRefNamed n;
        n.name = "Any";
        n.synthesized = true;
        return TypeRef(make(arena, std::move(n)));
    };
    std::vector<Param> ordinarySources;
    if (fn.params.empty() && expr.params.size() == 1 && expr.params[0].name == "it") {
    } else if (!expr.paramsWritten && expr.params.empty() && !fn.params.empty()) {
        // A bare lambda that reads no `it` declares no parameters; the expected callable's are supplied.
        for (size_t i = 0; i < fn.params.size(); i++) {
            Param p;
            p.name = fn.params.size() == 1 ? "it" : "__arg" + std::to_string(i);
            p.type = anyRef();
            ordinarySources.push_back(p);
        }
    } else {
        ordinarySources = expr.params;
    }
    std::vector<IrParam> ordinaryParams;
    for (size_t index = 0; index < ordinarySources.size(); index++) {
        const Param& p = ordinarySources[index];
        IrType t = index < fn.params.size() ? fn.params[index] : resolveType(p.type);
        std::string m = registerName(p.name);
        VariableSymbol v;
        v.name = p.name;
        v.type = t;
        table.defineVariable(v);
        ordinaryParams.emplace_back(m, t);
    }
    // Its code may run once the block of a `using` around it is over ([lowerUsing]).
    std::deque<ContextFrame> around = contextualValues;
    for (ContextFrame& frame : contextualValues) {
        if (!frame.written.empty()) frame.values = frame.written;
    }
    // A lambda that inherits its receivers declares none: the bindings are synthesized here.
    bool inheritsReceivers = expr.receivers.empty() && !fn.receivers.empty();
    std::vector<Param> receiverSources;
    if (inheritsReceivers) {
        for (size_t i = 0; i < fn.receivers.size(); i++) {
            Param p;
            p.name = fn.receivers.size() == 1 ? "self" : lambdaReceiverName(expr.line, expr.column, (int32_t)i);
            p.type = anyRef();
            receiverSources.push_back(p);
        }
    } else {
        receiverSources = expr.receivers;
    }
    std::vector<IrParam> receiverParams;
    for (size_t index = 0; index < receiverSources.size(); index++) {
        const Param& p = receiverSources[index];
        IrType t = index < fn.receivers.size() ? fn.receivers[index] : resolveType(p.type);
        std::string m = registerName(p.name);
        VariableSymbol v;
        v.name = p.name;
        v.type = t;
        v.mutable_ = false;
        v.valueMutable = p.modifier != ParamModifier::SHARED;
        table.defineVariable(v);
        receiverParams.emplace_back(m, t);
    }
    IrStmt positionalSelf;
    if (inheritsReceivers && receiverParams.size() > 1) {
        IrTypeTuple tuple;
        for (const auto& [n, t] : receiverParams) tuple.elements.push_back(t);
        IrType selfType = make(arena, std::move(tuple));
        std::string selfName = registerName("self");
        VariableSymbol v;
        v.name = "self";
        v.type = selfType;
        v.mutable_ = false;
        v.valueMutable = false;
        table.defineVariable(v);
        std::vector<IrExpr> elements;
        for (const auto& [n, t] : receiverParams) elements.push_back(var(n, t));
        positionalSelf = make(arena, IrStmtFinDecl{selfName, selfType, make(arena, IrExprTupleLit{std::move(elements), selfType})});
    }
    // A lambda's receivers are contextual values for its body, named or inherited.
    if (!receiverParams.empty()) {
        ContextFrame frame;
        for (const auto& [n, t] : receiverParams) frame.values.push_back(var(n, t));
        frame.prefersMembers = true;
        contextualValues.push_back(std::move(frame));
    }
    std::vector<Stmt> sourceBody;
    if (irIs<IrTypeUnit>(fn.ret)) {
        for (const Stmt& stmt : expr.body) {
            const StmtReturn* r = as<StmtReturn>(stmt);
            if (r && r->implicit && r->value) sourceBody.push_back(make(arena, StmtExprStmt{r->value, r->line, r->column, r->length}));
            else sourceBody.push_back(stmt);
        }
    } else {
        sourceBody = expr.body;
    }
    std::vector<IrStmt> loweredBody = unnarrowed([&] {
        std::vector<IrStmt> out = ownCopies(SymbolTable::lambdaOwner(expr.site));
        std::vector<IrStmt> lowered = lowerBody(sourceBody);
        out.insert(out.end(), lowered.begin(), lowered.end());
        return out;
    });
    std::vector<IrStmt> body;
    if (positionalSelf) body.push_back(positionalSelf);
    body.insert(body.end(), loweredBody.begin(), loweredBody.end());
    contextualValues = std::move(around);
    popNameScope();
    table.popScope();
    IrType retType = IrTypes::unit();
    for (const IrStmt& s : body) {
        const IrStmtReturn* r = as<IrStmtReturn>(s);
        if (r && r->value) {
            // An optional is what the closure answers, though the value in this `return` is a present one.
            retType = irIs<IrTypeNullable>(fn.ret) ? fn.ret : typeOf(r->value);
            break;
        }
    }
    std::vector<IrParam> irParams = ordinaryParams;
    irParams.insert(irParams.end(), receiverParams.begin(), receiverParams.end());
    // A referenced capture is the original binding: the environment holds its address.
    OrderedMap<std::string, CaptureMode> resolvedCaptures = table.lookupLambdaCaptures(expr);
    IrExprLambda lambda;
    lambda.params = std::move(irParams);
    lambda.body = std::move(body);
    IrTypeFunction lambdaType = fn;
    lambdaType.ret = retType;
    lambda.type = make(arena, std::move(lambdaType));
    for (const auto& [name, mode] : resolvedCaptures) {
        if (mode == CaptureMode::SHARED || mode == CaptureMode::MUTABLE) lambda.byRefCaptures.add(resolveName(name));
    }
    for (const auto& [name, mode] : resolvedCaptures) {
        if (mode != CaptureMode::SHARED && mode != CaptureMode::MUTABLE) lambda.valueCaptures.add(resolveName(name));
    }
    for (const auto& [name, mode] : resolvedCaptures) {
        if (mode == CaptureMode::CLONE) lambda.cloneCaptures.add(resolveName(name));
    }
    lambda.captureInitializers = std::move(captureInitializers);
    return make(arena, std::move(lambda));
}

}  // namespace azora
