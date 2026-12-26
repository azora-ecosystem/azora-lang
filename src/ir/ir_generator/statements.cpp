// IrGenerator: lowerStmtInner, every statement kind.
#include "ir/ir_generator.h"

#include "base/failure.h"
#include "base/text.h"
#include "frontend/assertion.h"
#include "ir/ir_rewriter.h"
#include "semantic/index_operators.h"
#include "semantic/member_types.h"
#include "semantic/slot_patterns.h"
#include "semantic/step_text.h"

#include <algorithm>

namespace azora {

namespace {

VariableSymbol variable(const std::string& name, const IrType& type, bool mutable_) {
    VariableSymbol v;
    v.name = name;
    v.type = type;
    v.mutable_ = mutable_;
    return v;
}

}  // namespace

/**
 * `using place.inside(node) { … }`: a value made for the block is made once, in
 * a local that goes with the block. A closure written there may be called after
 * that, so its code makes a value of its own.
 */
IrStmt IrGenerator::lowerUsing(const StmtUsingContext& stmt) {
    ContextFrame frame{{}, true, {}};
    std::vector<IrStmt> made;
    IrRewriting::Rewriter outside{arena, [&](const IrExpr& e) -> IrExpr {
                                      if (is<IrExprLambda>(e)) return e;
                                      const IrExprVar* name = as<IrExprVar>(e);
                                      if (!name) return IrExpr{};
                                      for (const ContextFrame& open : contextualValues) {
                                          for (size_t i = 0; i < open.written.size(); i++) {
                                              if (const IrExprVar* held = as<IrExprVar>(open.values[i]); held && held->name == name->name) return open.written[i];
                                          }
                                      }
                                      return IrExpr{};
                                  }, {}, {}, {}};
    for (const Expr& source : stmt.values) {
        IrExpr value = lowerExpr(source);
        frame.written.push_back(outside.expr(value));
        if (ownsBinding(TypeAnnotation{}, source, value)) {
            std::string held = "__using_" + std::to_string(usingCounter++);
            made.push_back(make(arena, IrStmtVarDecl{held, typeOf(value), value, std::nullopt, true, false, true}));
            value = var(held, typeOf(value));
        }
        frame.values.push_back(value);
    }
    contextualValues.push_back(std::move(frame));
    struct Restore {
        IrGenerator& self;
        ~Restore() { self.contextualValues.pop_back(); }
    } restore{*this};
    std::vector<IrStmt> body = lowerScopedBody(stmt.body);
    // One that only closures ask for is made by them.
    OrderedSet<std::string> named = referencedNames(body);
    made.erase(std::remove_if(made.begin(), made.end(), [&](const IrStmt& local) { return !named.contains(cast<IrStmtVarDecl>(local).name); }), made.end());
    if (made.empty()) return make(arena, IrStmtScope{std::move(body)});
    made.insert(made.end(), body.begin(), body.end());
    return make(arena, IrStmtScope{std::move(made)});
}

/** A binding that holds nothing until the `when` after it gives it a value, of the type those values meet at. */
IrStmt IrGenerator::lowerLateBinding(const StmtVarDecl& s) {
    const SymbolTable::LateBinding* holds = table.lookupLateBinding(s);
    TypeRef ref = s.type.ref ? s.type.ref : holds ? holds->ref : TypeRef{};
    IrType type = s.type.ref ? resolveType(s.type.ref, scopeTypeParams) : holds ? holds->type : IrTypes::any();
    declareAs(s.name, ref);
    std::string mangled = registerLocal(s.name);
    table.defineVariable(variable(s.name, type, true));
    knownEnumValues.remove(mangled);
    bool owns = !lentRef(ref) && !(holds && holds->lent) && (hasOwner(type) || copiedByValue(type));
    return make(arena, IrStmtVarDecl{mangled, type, lowerExpr(s.initializer), std::nullopt, s.valueMutable, false, owns});
}

IrStmt IrGenerator::lowerStmtInner(const Stmt& stmt) {
    switch (stmt.kind()) {
        case StmtKind::None:
            AZORA_UNREACHABLE();
        // Injection removes every body import; the validator rejects any left.
        case StmtKind::Import: return make(arena, IrStmtScope{});
        case StmtKind::VarDecl: {
            const StmtVarDecl& s = cast<StmtVarDecl>(stmt);
            if (s.late) return lowerLateBinding(s);
            IrExpr init = expecting(s.type.ref, [&] {
                if (IrExpr number = numberLiteralAs(s.initializer, s.type.ref)) return number;
                IrExpr literal = literalAtDeclaredType(s.initializer, typeAnnotationOrNull(s.type));
                return withBindingCopy(s.type, s.initializer, literal ? literal : coerceToFloat(lowerExpr(s.initializer), typeAnnotationOrNull(s.type)));
            });
            declareRef(s.name, s.type, s.initializer);
            IrType type = resolveTypeAnnotation(s.type, init);
            std::string mangled = registerLocal(s.name);
            table.defineVariable(variable(s.name, type, true));
            if (IrExprEnumLiteral* e = as<IrExprEnumLiteral>(init)) knownEnumValues.set(mangled, e);
            else knownEnumValues.remove(mangled);
            if (const IrExprVar* v = as<IrExprVar>(init); v && caughtErrors.contains(v->name)) caughtErrors.add(mangled);
            if (!s.lazy) stampDrops(mangled, type, s.initializer);
            // `var best: Mesh? = null` owns what it is given later; a `var best: Mesh&?` shows it where it is.
            bool owns = is<ExprNullLiteral>(s.initializer) ? !lentRef(s.type.ref) && (hasOwner(type) || copiedByValue(type)) : ownsBinding(s.type, s.initializer, init);
            IrExpr descriptor;
            const IrExprCall* moved = as<IrExprCall>(init);
            if (irIs<IrTypeAny>(type) && moved && moved->name == "__take") {
                if (std::optional<std::string> param = describedParam(s.initializer)) {
                    if (const IrExpr* drop = dropSources.get(*param)) descriptor = *drop;
                }
            }
            return make(arena, IrStmtVarDecl{mangled, type, init, std::nullopt, s.valueMutable, s.lazy, owns || descriptor, descriptor});
        }
        case StmtKind::FinDecl: {
            const StmtFinDecl& s = cast<StmtFinDecl>(stmt);
            IrExpr init = expecting(s.type.ref, [&] {
                if (IrExpr number = numberLiteralAs(s.initializer, s.type.ref)) return number;
                IrExpr literal = literalAtDeclaredType(s.initializer, typeAnnotationOrNull(s.type));
                return withBindingCopy(s.type, s.initializer, literal ? literal : coerceToFloat(lowerExpr(s.initializer), typeAnnotationOrNull(s.type)), true, s.synthesized);
            });
            declareRef(s.name, s.type, s.initializer);
            IrType type = resolveTypeAnnotation(s.type, init);
            std::string mangled = registerLocal(s.name);
            VariableSymbol bound = variable(s.name, type, false);
            if (irIs<IrTypeAny>(type)) bound.holds = heldType(s.initializer, init);
            table.defineVariable(bound);
            if (IrExprEnumLiteral* e = as<IrExprEnumLiteral>(init)) knownEnumValues.set(mangled, e);
            else knownEnumValues.remove(mangled);
            if (const IrExprVar* v = as<IrExprVar>(init); v && caughtErrors.contains(v->name)) caughtErrors.add(mangled);
            if (s.lazy) registerLazyReactiveDependencies(mangled, init);
            else stampDrops(mangled, type, s.initializer);
            bool owns = ownsBinding(s.type, s.initializer, init);
            if (owns && irIs<IrTypeTuple>(type)) ownedTuples.set(mangled, takenParts(init));
            else ownedTuples.remove(mangled);
            return make(arena, IrStmtFinDecl{mangled, type, init, std::nullopt, s.lazy, owns});
        }
        case StmtKind::LetDecl: {
            const StmtLetDecl& s = cast<StmtLetDecl>(stmt);
            IrExpr init = expecting(s.type.ref, [&] {
                if (IrExpr number = numberLiteralAs(s.initializer, s.type.ref)) return number;
                IrExpr literal = literalAtDeclaredType(s.initializer, typeAnnotationOrNull(s.type));
                return withBindingCopy(s.type, s.initializer, literal ? literal : coerceToFloat(lowerExpr(s.initializer), typeAnnotationOrNull(s.type)), true, true);
            });
            declareRef(s.name, s.type, s.initializer);
            IrType type = resolveTypeAnnotation(s.type, init);
            std::string mangled = registerLocal(s.name);
            VariableSymbol bound = variable(s.name, type, false);
            if (irIs<IrTypeAny>(type)) bound.holds = heldType(s.initializer, init);
            table.defineVariable(bound);
            if (IrExprEnumLiteral* e = as<IrExprEnumLiteral>(init)) knownEnumValues.set(mangled, e);
            else knownEnumValues.remove(mangled);
            if (const IrExprVar* v = as<IrExprVar>(init); v && caughtErrors.contains(v->name)) caughtErrors.add(mangled);
            if (s.lazy) registerLazyReactiveDependencies(mangled, init);
            else stampDrops(mangled, type, s.initializer);
            return make(arena, IrStmtLetDecl{mangled, type, init, std::nullopt, s.lazy, ownsBinding(s.type, s.initializer, init)});
        }
        case StmtKind::DeepInlineBlock: fail("DeepInlineBlock should have been resolved by CTCE before IR generation");
        case StmtKind::NoInline: return lowerStmt(cast<StmtNoInline>(stmt).stmt);
        case StmtKind::InlineBlock: fail("InlineBlock should have been resolved by CTCE before IR generation");
        case StmtKind::InlineFor: fail("InlineFor should have been resolved by CTCE before IR generation");
        case StmtKind::InlineFin: fail("InlineFin should have been resolved by CTCE before IR generation");
        case StmtKind::InlineLet: fail("InlineLet should have been resolved by CTCE before IR generation");
        case StmtKind::InlineVar: fail("InlineVar should have been resolved by CTCE before IR generation");
        case StmtKind::InlineAssignment: fail("InlineAssignment should have been resolved by CTCE before IR generation");
        case StmtKind::Assignment: {
            const StmtAssignment& s = cast<StmtAssignment>(stmt);
            std::string name = resolveName(s.name);
            // `v += x` where `v`'s type declares an in-place `oper+=`: call it instead.
            const VariableSymbol* symbol = table.lookupVariable(s.name);
            if (IrStmt inPlace = inPlaceCompound(s.compoundOp, s.value, symbol ? symbol->type : IrType{})) return inPlace;
            symbol = table.lookupVariable(s.name);
            IrType declared = symbol ? symbol->type : IrTypes::any();
            const TypeRef* held = declaredRefs.get(s.name);
            IrExpr number = held ? numberLiteralAs(s.value, *held) : IrExpr{};
            auto lowered = [&] { return expecting(held ? *held : TypeRef{}, [&] { return lowerExpr(s.value); }); };
            IrExpr value = number ? number : intoNullable(coerceToFloat(lowered(), declared), declared);
            knownEnumValues.remove(name);
            if (!s.compoundOp) stampDrops(name, declared, s.value);
            return make(arena, IrStmtAssignment{name, value});
        }
        case StmtKind::Exchange: {
            const StmtExchange& s = cast<StmtExchange>(stmt);
            IrExpr left = lowerExpr(s.left);
            IrExpr right = lowerExpr(s.right);
            for (const IrExpr& place : {left, right}) {
                if (const IrExprVar* v = as<IrExprVar>(place)) knownEnumValues.remove(v->name);
            }
            return irExchange(arena, left, right);
        }
        case StmtKind::IndexAssign: {
            const StmtIndexAssign& s = cast<StmtIndexAssign>(stmt);
            // `p.*[i] = v` writes the i-th slot; see bufferPointerTarget.
            Expr bufferTarget = bufferPointerTarget(s.target);
            IrExpr target = lowerExpr(bufferTarget ? bufferTarget : s.target);
            IrType tt = typeOf(target);
            // `v[i] = x` - the vector with one lane replaced, stored back where it was.
            if (irIs<IrTypeVector>(tt)) return lowerVectorLaneStore(target, lowerExpr(s.index), s.value);
            // User-defined index-assign operator (`oper[]=`) on a struct -> Type_indexSet(self, i, v).
            if (const IrTypeNamed* n = irAs<IrTypeNamed>(tt)) {
                IrExpr selectedIndex;
                auto mangled = table.lookupMethod(n->name, "oper[]=");
                if (!mangled && IndexOperators::overloaded(table, n->name, "oper[]=")) {
                    selectedIndex = lowerKept(s.index);
                    mangled = table.lookupOperator(n->name, "oper[]=", operandKeyOf(typeOf(selectedIndex)), literalOperandOf(s.index));
                }
                if (mangled) {
                    mangled = typedOperator(*n, *mangled);
                    // The operator's parameters read the receiver's arguments.
                    const FunctionSymbol* f = table.lookupFunction(*mangled);
                    if (!f) failWith(FailureKind::NullPointer, "");
                    FunctionSymbol typed = instantiateMember(arena, table, *n, *f);
                    auto given = [&](const Expr& argument, size_t slot) {
                        if (slot >= typed.params.size()) return lowerKept(argument);
                        const IrType& bound = typed.params[slot].second;
                        IrExpr value = coerceToFloat(slot == 1 && selectedIndex ? selectedIndex : lowerKept(argument), bound);
                        return slot < f->params.size() ? seenAsBound(value, f->params[slot].second, bound) : value;
                    };
                    IrExpr index = given(s.index, 1);
                    IrExpr value = given(s.value, 2);
                    std::vector<IrExpr> args{target, index, value};
                    for (const IrExpr& d : operatorDescriptorArgs(*n, *mangled, s.target, s.line)) args.push_back(d);
                    return make(arena, IrStmtExprStmt{call(*mangled, std::move(args), IrTypes::unit())});
                }
                if (const SpecMethodSig* sig = table.lookupSpecMethod(n->name, "oper[]=")) {
                    SpecMethodSig required = instantiateSpecMember(arena, table, *n, *sig);
                    IrExpr index = givenToSpec(copiedArgument(s.index), *sig, required, 0);
                    IrExpr value = givenToSpec(copiedArgument(s.value), *sig, required, 1);
                    return make(arena, IrStmtExprStmt{make(arena, IrExprMethodCall{target, IndexOperators::viewMember(table, *n, "oper[]="), {index, value}, IrTypes::unit()})});
                }
            }
            IrExpr index = lowerExpr(s.index);
            IrType element = IrTypes::any();
            if (const IrTypeArray* a = irAs<IrTypeArray>(tt)) element = a->element;
            else if (const IrTypePointer* p = irAs<IrTypePointer>(tt)) element = p->inner;
            else if (const IrTypeMap* m = irAs<IrTypeMap>(tt)) element = m->value;
            // Storing a place of a `Copy` type stores a copy of it, as binding one does.
            TypeRef held = elementRefOf(declaredRefOf(s.target));
            IrExpr value = coerceToFloat(expecting(held, [&] { return lowerExpr(s.value); }), element);
            if (!irIs<IrTypeArray>(tt) || !irCast<IrTypeArray>(tt).lent) value = withImplicitCopy(s.value, value);
            return make(arena, IrStmtIndexAssign{target, index, value});
        }
        case StmtKind::DerefAssign: {
            const StmtDerefAssign& s = cast<StmtDerefAssign>(stmt);
            IrExpr target = lowerExpr(s.target);
            IrExpr value = lowerExpr(s.value);
            return make(arena, IrStmtExprStmt{call("__derefAssign", {target, value}, IrTypes::unit())});
        }
        case StmtKind::MemberAssign: {
            const StmtMemberAssign& s = cast<StmtMemberAssign>(stmt);
            IrExpr target = autoDerefMemberTarget(lowerExpr(s.target), s.name, false);
            // `v.x = 1.0` - as `v[0] = 1.0`.
            if (irIs<IrTypeVector>(typeOf(target))) {
                if (std::optional<int32_t> lane = vectorLaneNamed(s.name)) return lowerVectorLaneStore(target, make(arena, IrExprIntLiteral{*lane}), s.value);
            }
            const IrTypeNamed* owner = irAs<IrTypeNamed>(typeOf(target));
            const StructType* structType = owner ? table.lookupStruct(owner->name) : nullptr;
            const StructField* field = structType ? structType->field(s.name) : nullptr;
            // A field declared as a type parameter holds the target's argument for it.
            IrType fieldType = field ? instantiateField(arena, *structType, *owner, *field) : IrType{};
            // As for an element: a field given a place of a `Copy` type gets a copy, unless it is declared a borrow.
            IrExpr value = coerceToFloat(expecting(fieldRefOf(s.target, s.name), [&] { return lowerExpr(s.value); }), fieldType ? fieldType : IrTypes::any());
            if (!field || !lentRef(field->typeRef)) value = withImplicitCopy(s.value, value);
            if (field && fieldType) value = seenAsBound(value, field->type, fieldType);
            return make(arena, IrStmtMemberAssign{target, s.name, value});
        }
        case StmtKind::Return: {
            const StmtReturn& s = cast<StmtReturn>(stmt);
            if (!s.value) return make(arena, IrStmtReturn{});
            // `return 1` from a `Number` type parameter's code hands back that type's one.
            IrExpr lowered = numberLiteralAs(s.value, currentReturnRef);
            if (!lowered) lowered = expecting(currentReturnRef, [&] { return coerceToFloat(lowerExpr(s.value), currentReturnType()); });
            // A returned value belongs to the caller: a place the function does not own is handed over as a copy.
            if (returnsUnownedPlace(s.value) && !borrowedRef(currentReturnRef)) lowered = withImplicitCopy(s.value, lowered);
            return make(arena, IrStmtReturn{lowered});
        }
        case StmtKind::ExprStmt: return make(arena, IrStmtExprStmt{lowerExpr(cast<StmtExprStmt>(stmt).expr)});
        case StmtKind::If: {
            const StmtIf& s = cast<StmtIf>(stmt);
            IrExpr cond = lowerExpr(s.condition);
            std::vector<IrStmt> thenBranch = narrowing(s.condition, true, [&] { return lowerScopedBody(s.thenBranch); });
            std::optional<std::vector<IrStmt>> elseBranch;
            if (s.elseBranch) elseBranch = narrowing(s.condition, false, [&] { return lowerScopedBody(*s.elseBranch); });
            return make(arena, IrStmtIf{cond, std::move(thenBranch), std::move(elseBranch)});
        }
        case StmtKind::InlineIf:
            fail("line " + std::to_string(cast<StmtInlineIf>(stmt).line) + ": 'inline if' condition was not decidable at compile time" +
                 (currentTraceOwner ? " in '" + *currentTraceOwner + "'" : ""));
        case StmtKind::DeepInlineIf: fail("DeepInlineIf should have been resolved by CTCE before IR generation");
        case StmtKind::Scope: {
            table.pushScope();
            pushNameScope();
            std::vector<IrStmt> stmts = lowerBody(cast<StmtScope>(stmt).body);
            popNameScope();
            table.popScope();
            return make(arena, IrStmtScope{std::move(stmts)});
        }
        case StmtKind::Assert: {
            const StmtAssert& s = cast<StmtAssert>(stmt);
            IrExpr cond = lowerExpr(s.condition);
            IrExpr msg = lowerExpr(s.message);
            auto [source, op] = assertionComparison(s.condition);
            const auto* binary = as<IrExprBinary>(cond);
            auto printable = [&](const IrExpr& value) {
                IrType type = typeOf(value);
                if (const auto* named = irAs<IrTypeNamed>(type)) return table.lookupEnum(named->name) != nullptr;
                return IrTypes::isNumeric(type) || irIs<IrTypeBool>(type) || irIs<IrTypeString>(type) || irIs<IrTypeChar>(type);
            };
            const auto* compare = binary ? as<IrExprCall>(binary->left) : nullptr;
            if (!source || !binary || !printable(binary->left) || !printable(binary->right) ||
                (compare && startsWith(compare->name, "__witness_"))) {
                return make(arena, IrStmtAssert{cond, msg});
            }

            // Snapshot even a plain variable: evaluating the right operand or
            // the failure message can change it. Only failure builds the text.
            std::vector<IrStmt> body;
            auto capture = [&](IrExpr value) {
                std::string name = "__assert_" + std::to_string(mangledCounter++);
                body.push_back(make(arena, IrStmtFinDecl{name, typeOf(value), value}));
                return var(name, typeOf(value));
            };
            IrExpr left = capture(binary->left);
            IrExpr right = capture(binary->right);
            cond = make(arena, IrExprBinary{left, binary->op, right, binary->type});
            msg = make(arena, IrExprStringTemplate{{irExprPart(msg), irLiteralPart(" ("), renderedElement(left),
                                                   irLiteralPart(" " + op + " "), renderedElement(right), irLiteralPart(")")}});
            body.push_back(make(arena, IrStmtAssert{cond, msg}));
            return make(arena, IrStmtScope{std::move(body)});
        }
        case StmtKind::Trace: {
            const StmtTrace& s = cast<StmtTrace>(stmt);
            if (traceLevel == "off") return make(arena, IrStmtScope{});
            IrExpr level = lowerExpr(s.level ? s.level : defaultTraceLevel(s.line));
            IrExpr original = level;
            IrExpr displayLevel = level;
            if (const IrExprVar* v = as<IrExprVar>(level)) {
                if (IrExprEnumLiteral* const* known = knownEnumValues.get(v->name)) displayLevel = *known;
            }
            const auto* logLevels = table.lookupEnum("LogLevel");
            std::vector<std::string> variants = logLevels ? *logLevels : std::vector<std::string>{};
            auto first = std::find_if(variants.begin(), variants.end(), [&](const auto& v) { return lowercase(v) == traceLevel; });
            IrExpr enabled;
            std::vector<IrStmt> body;
            if (traceLevel != "debug") {
                if (const auto* literal = as<IrExprEnumLiteral>(level)) {
                    if (std::find(first, variants.end(), literal->variant) == variants.end()) return make(arena, IrStmtScope{});
                } else {
                    // Evaluate a computed level once, including the receiver of a lifted body.
                    std::string name = "__trace_" + std::to_string(mangledCounter++);
                    body.push_back(make(arena, IrStmtFinDecl{name, typeOf(level), level}));
                    level = var(name, typeOf(level));
                    for (auto it = first; it != variants.end(); ++it) {
                        IrExpr test = make(arena, IrExprBinary{level, IrBinaryOp::EQ, irEnumLiteral(arena, "LogLevel", *it), IrTypes::boolean()});
                        enabled = enabled ? IrExpr(make(arena, IrExprBinary{enabled, IrBinaryOp::OR, test, IrTypes::boolean()})) : test;
                    }
                }
            }
            IrExpr msg = lowerExpr(s.message);
            if (enabled && s.liftBody) msg = replaceExpr(msg, original, level);
            IrStmt trace = s.liftBody ? liftTrace(level, displayLevel, msg, variants)
                                     : IrStmt(make(arena, IrStmtTrace{level, msg, variants, true, s.explicitLevel, displayLevel}));
            as<IrStmtTrace>(trace)->toStderr = traceToStderr;
            if (!enabled) return trace;
            body.push_back(make(arena, IrStmtIf{enabled, {trace}}));
            return make(arena, IrStmtScope{std::move(body)});
        }
        case StmtKind::While: {
            const StmtWhile& s = cast<StmtWhile>(stmt);
            IrExpr cond = lowerExpr(s.condition);
            table.pushScope();
            pushNameScope();
            std::vector<IrStmt> body = narrowing(s.condition, true, [&] { return lowerBody(s.body); });
            popNameScope();
            table.popScope();
            return make(arena, IrStmtWhile{cond, std::move(body), s.label});
        }
        case StmtKind::For: return lowerFor(cast<StmtFor>(stmt));
        case StmtKind::Loop: {
            const StmtLoop& s = cast<StmtLoop>(stmt);
            table.pushScope();
            pushNameScope();
            std::vector<IrStmt> body = lowerBody(s.body);
            popNameScope();
            table.popScope();
            if (s.iterable) {
                // `loop iterable { body }` -> iterable.reset(); while iterable.hasNext() { body }
                IrExpr iter = lowerExpr(s.iterable);
                IrStmt reset = make(arena, IrStmtExprStmt{iteratorCall(iter, "reset", IrTypes::unit())});
                IrExpr cond = iteratorCall(iter, "hasNext", IrTypes::boolean());
                return make(arena, IrStmtScope{{reset, make(arena, IrStmtWhile{cond, std::move(body), s.label})}});
            }
            return make(arena, IrStmtLoop{std::move(body), s.label});
        }
        case StmtKind::Break: return make(arena, IrStmtBreak{cast<StmtBreak>(stmt).label});
        case StmtKind::Continue: return make(arena, IrStmtContinue{cast<StmtContinue>(stmt).label});
        case StmtKind::Defer: {
            const StmtDefer& s = cast<StmtDefer>(stmt);
            return make(arena, IrStmtDefer{lowerScopedBody(s.body), s.onFail, s.suppress});
        }
        case StmtKind::RemDecl: {
            const StmtRemDecl& s = cast<StmtRemDecl>(stmt);
            IrExpr init = lowerExpr(s.initializer);
            IrType type = resolveTypeAnnotation(s.type, init);
            std::string mangled = registerLocal(s.name);
            VariableSymbol v = variable(s.name, type, nameRebindable(s.binding));
            v.valueMutable = valueMutable(s.binding);
            table.defineVariable(v);
            reactiveNames.add(s.name);
            ReactiveLifetime lifetime = s.kind == ReactiveKind::REMEMBER ? ReactiveLifetime::REMEMBER
                                        : s.kind == ReactiveKind::RETAIN ? ReactiveLifetime::RETAIN
                                                                         : ReactiveLifetime::PRESERVE;
            switch (s.binding) {
                case BindingKind::VAR: return make(arena, IrStmtVarDecl{mangled, type, init, lifetime, true});
                case BindingKind::VAL: return make(arena, IrStmtVarDecl{mangled, type, init, lifetime, false});
                case BindingKind::LET: return make(arena, IrStmtLetDecl{mangled, type, init, lifetime});
                case BindingKind::FIN: return make(arena, IrStmtFinDecl{mangled, type, init, lifetime});
            }
            AZORA_UNREACHABLE();
        }
        case StmtKind::Effect: {
            const StmtEffect& s = cast<StmtEffect>(stmt);
            if (s.deferred) return make(arena, IrStmtDefer{lowerEffectStatements(s.body)});
            std::vector<IrStmt> loweredBody = lowerEffectStatements(s.body);
            bool automatic = !s.dependencies;
            OrderedSet<std::string> dependencies;
            if (s.dependencies) {
                for (const Expr& d : *s.dependencies) {
                    for (const std::string& n : dependencyNames(d)) dependencies.add(n);
                }
            } else {
                dependencies = automaticEffectDependencies(loweredBody);
            }
            int32_t id = nextEffectId++;
            std::vector<std::string> resolved;
            for (const std::string& d : dependencies) resolved.push_back(resolveName(d));
            // A condition's dependencies are the names it reads, collected above from the same expression.
            IrExpr condition = s.condition ? lowerExpr(s.condition) : IrExpr{};
            return make(arena, IrStmtEffect{id, std::move(resolved), std::move(loweredBody), automatic, condition});
        }
        case StmtKind::UsingContext: return lowerUsing(cast<StmtUsingContext>(stmt));
        case StmtKind::Yield: return make(arena, IrStmtYield{lowerExpr(cast<StmtYield>(stmt).value)});
        case StmtKind::When: {
            const StmtWhen& s = cast<StmtWhen>(stmt);
            // A type parameter's value is compared by its concrete type's `==`: each pattern becomes a condition.
            if (describedParam(s.scrutinee)) return lowerDescribedWhen(s);
            IrExpr scrutinee = lowerExpr(s.scrutinee);
            if (asksKnownType(s, scrutinee)) return lowerDescribedWhen(s);
            std::optional<std::string> scrutineeSlot;
            if (const IrTypeNamed* n = irAs<IrTypeNamed>(typeOf(scrutinee)); n && table.lookupSlot(n->name)) scrutineeSlot = n->name;
            std::vector<IrWhenBranch> branches;
            for (const WhenBranch& b : s.branches) {
                std::optional<std::vector<IrParam>> slotBindings;
                std::vector<IrExpr> irPatterns;
                std::vector<size_t> bindingPatterns;
                for (const Expr& pat : b.patterns) {
                    std::optional<SlotPatterns::Parts> parts = SlotPatterns::parts(pat, scrutineeSlot);
                    const SlotVariants* slotVariants = parts ? table.lookupSlot(parts->slot) : nullptr;
                    if (parts && slotVariants) {
                        bool known = std::any_of(slotVariants->begin(), slotVariants->end(), [&](const auto& v) { return v.first == parts->variant; });
                        const IrTypeNamed* matched = variantEnumOf(typeOf(scrutinee));
                        bool same = matched && table.canonicalTypeName(matched->name) == table.canonicalTypeName(parts->slot);
                        std::vector<IrType> payloads = payloadsOf(same ? IrType(const_cast<IrTypeNamed*>(matched)) : named(parts->slot), parts->variant);
                        std::vector<std::string> bindNames;
                        for (const Expr& binding : parts->bindings) bindNames.push_back(cast<ExprIdentifier>(binding).name);
                        if (known) {
                            std::vector<IrParam> zipped;
                            for (size_t i = 0; i < bindNames.size() && i < payloads.size(); i++) zipped.emplace_back(bindNames[i], payloads[i]);
                            slotBindings = zipped;
                        }
                        if (!bindNames.empty()) bindingPatterns.push_back(irPatterns.size());
                        irPatterns.push_back(make(arena, IrExprSlotPattern{parts->slot, parts->variant, bindNames, payloads}));
                    } else {
                        irPatterns.push_back(casePattern(patternAt(pat, typeOf(scrutinee)), typeOf(scrutinee)));
                    }
                }
                std::vector<IrStmt> body;
                if (slotBindings) {
                    table.pushScope();
                    pushNameScope();
                    for (const auto& [name, type] : *slotBindings) {
                        registerName(name);
                        table.defineVariable(variable(name, type, true));
                    }
                    // A name another in scope has too is bound by the name the body reads it by.
                    for (size_t at : bindingPatterns) {
                        IrExprSlotPattern bound = cast<IrExprSlotPattern>(irPatterns[at]);
                        for (std::string& name : bound.bindings) name = resolveName(name);
                        irPatterns[at] = make(arena, std::move(bound));
                    }
                    struct Restore {
                        IrGenerator& self;
                        ~Restore() {
                            self.popNameScope();
                            self.table.popScope();
                        }
                    } restore{*this};
                    body = lowerBody(b.body);
                } else {
                    body = lowerScopedBody(b.body);
                }
                branches.push_back(IrWhenBranch{std::move(irPatterns), std::move(body)});
            }
            std::optional<std::vector<IrStmt>> elseBranch;
            if (s.elseBranch) elseBranch = lowerScopedBody(*s.elseBranch);
            if (IrStmt inTurn = lowerValueWhen(scrutinee, branches, elseBranch)) return inTurn;
            return make(arena, IrStmtWhen{scrutinee, std::move(branches), std::move(elseBranch)});
        }
        case StmtKind::Throw: return make(arena, IrStmtThrow{lowerExpr(cast<StmtThrow>(stmt).value)});
        case StmtKind::Panic: {
            const StmtPanic& s = cast<StmtPanic>(stmt);
            if (s.inlinePanic) fail("inline panic should have been resolved by CTCE before IR generation");
            // Panic has no successful result: Nothing keeps bottom-type flow through the backends.
            return make(arena, IrStmtExprStmt{call("__panic", {lowerExpr(s.message)}, IrTypes::nothing())});
        }
        case StmtKind::Try: {
            const StmtTry& s = cast<StmtTry>(stmt);
            table.pushScope();
            pushNameScope();
            std::vector<IrStmt> body = lowerBody(s.body);
            popNameScope();
            table.popScope();
            std::optional<std::string> catchIrName;
            std::optional<std::vector<IrStmt>> catchBody;
            if (s.catchBody) {
                table.pushScope();
                pushNameScope();
                if (s.catchName) {
                    catchIrName = registerName(*s.catchName);
                    caughtErrors.add(*catchIrName);
                    table.defineVariable(variable(*s.catchName, IrTypes::any(), false));
                }
                catchBody = lowerBody(*s.catchBody);
                popNameScope();
                table.popScope();
            }
            return make(arena, IrStmtTry{std::move(body), catchIrName, std::move(catchBody)});
        }
        case StmtKind::InlineAssert: fail("InlineAssert should have been resolved by CTCE before IR generation");
        case StmtKind::InlineTrace: fail("InlineTrace should have been resolved by CTCE before IR generation");
    }
    AZORA_UNREACHABLE();
}

/** `for` statements. */
IrStmt IrGenerator::lowerFor(const StmtFor& stmt) {
    const ExprRange* range = as<ExprRange>(stmt.iterable);
    // A range of any other `Step` type walks by row index, and so does a `Range<T>` value.
    TypeRef bounds = table.lookupRangeBounds(stmt.iterable);
    IrType walked = bounds ? resolveType(bounds, scopeTypeParams) : IrType{};
    if (range && walked && !irEquals(walked, IrTypes::intType())) return lowerWalk(stmt, range);
    if (!range && walked) return lowerWalk(stmt, nullptr);
    if (range) {
        IrExpr start = lowerExpr(range->from);
        IrExpr end = lowerExpr(range->to);
        IrExpr writtenStep = stmt.step ? lowerExpr(stmt.step) : IrExpr{};
        // The bounds and the step are evaluated once, in that order, and the step must move forward.
        std::vector<IrStmt> prelude;
        std::optional<std::tuple<IrExpr, IrExpr, IrExpr>> step;
        if (writtenStep) {
            auto held = [&](const std::string& source, const IrExpr& value) -> IrExpr {
                std::string name = registerName(source);
                IrType type = typeOf(value);
                table.defineVariable(variable(source, type, false));
                prelude.push_back(make(arena, IrStmtFinDecl{name, type, value}));
                return var(name, type);
            };
            int32_t n = walkCounter++;
            std::string prefix = "__for" + std::to_string(n);
            IrExpr heldStart = held(prefix + "_start", start);
            IrExpr heldEnd = held(prefix + "_end", end);
            IrExpr heldStep = held(prefix + "_step", writtenStep);
            prelude.push_back(make(
                arena, IrStmtIf{make(arena, IrExprBinary{heldStep, IrBinaryOp::LTE, make(arena, IrExprIntLiteral{0}), IrTypes::boolean()}),
                                {make(arena, IrStmtExprStmt{call("__panic",
                                                                 {make(arena, IrExprStringLiteral{"the step 'by " + stepText(stmt.step) +
                                                                                                  "' does not move the range forward"})},
                                                                 IrTypes::nothing())})},
                                std::nullopt}));
            step = std::make_tuple(heldStart, heldEnd, heldStep);
        }
        table.pushScope();
        pushNameScope();
        std::string counter = registerLocal(stmt.name);
        table.defineVariable(variable(stmt.name, IrTypes::intType(), true));
        std::optional<std::string> index;
        if (stmt.indexName) {
            index = registerLocal(*stmt.indexName);
            table.defineVariable(variable(*stmt.indexName, IrTypes::intType(), false));
        }
        std::vector<IrStmt> body = lowerBody(stmt.body);
        popNameScope();
        table.popScope();
        IrStmtFor loop;
        loop.counter = counter;
        loop.start = step ? std::get<0>(*step) : start;
        loop.end = step ? std::get<1>(*step) : end;
        loop.inclusive = range->inclusive;
        loop.body = std::move(body);
        loop.step = step ? std::get<2>(*step) : IrExpr{};
        loop.descending = range->descending;
        loop.label = stmt.label;
        loop.indexName = index;
        IrStmt lowered = make(arena, std::move(loop));
        if (prelude.empty()) return lowered;
        prelude.push_back(lowered);
        return make(arena, IrStmtScope{std::move(prelude)});
    }
    // For-in over a non-range iterable (array, flow, channel): for-each.
    IrExpr iterable = lowerExpr(stmt.iterable);
    IrType iterableType = typeOf(iterable);
    bool owned = ownsBinding(TypeAnnotation{}, stmt.iterable, iterable);
    // An iterator walks itself: `for row in query` positions it, asks whether there is a row, and binds it.
    IrType iteratorElement;
    if (const IrTypeNamed* n = irAs<IrTypeNamed>(iterableType)) {
        if (std::optional<std::string> next = table.lookupMethod(n->name, "next")) {
            const FunctionSymbol* f = table.lookupFunction(*next);
            if (f && table.lookupMethod(n->name, "hasNext")) iteratorElement = f->returnType;
        }
    }
    if (iteratorElement) {
        table.pushScope();
        pushNameScope();
        std::vector<IrStmt> scope;
        // One a call makes or lends is asked for once.
        if (!is<IrExprVar>(iterable) && !is<IrExprMember>(iterable) && !is<IrExprIndex>(iterable)) {
            std::string walked = registerName("__walked_" + std::to_string(stmt.line) + "_" + std::to_string(stmt.column));
            scope.push_back(make(arena, IrStmtVarDecl{walked, iterableType, iterable, std::nullopt, true, false, owned}));
            iterable = var(walked, iterableType);
        }
        TypeRef savedRowRef = declareAs(stmt.name, memberRefOf(stmt.iterable, "next"));
        std::string row = registerLocal(stmt.name);
        table.defineVariable(variable(stmt.name, iteratorElement, false));
        std::optional<std::string> index;
        if (stmt.indexName) {
            index = registerLocal(*stmt.indexName);
            table.defineVariable(variable(*stmt.indexName, IrTypes::intType(), false));
        }
        // A row `next` makes is the turn's own; one it lends (`next(): Item!`) stays where it is.
        IrExpr next = iteratorCall(iterable, "next", iteratorElement);
        IrStmt bind = make(arena, IrStmtVarDecl{row, iteratorElement, next, std::nullopt, true, false, ownsBinding(TypeAnnotation{}, Expr{}, next)});
        std::vector<IrStmt> body = lowerBody(stmt.body);
        if (index) body = rewriteContinuesForIndex(body, *index, stmt.label);
        declareAs(stmt.name, savedRowRef);
        popNameScope();
        table.popScope();
        IrStmt reset = make(arena, IrStmtExprStmt{iteratorCall(iterable, "reset", IrTypes::unit())});
        IrExpr cond = iteratorCall(iterable, "hasNext", IrTypes::boolean());
        scope.push_back(reset);
        if (index) scope.push_back(make(arena, IrStmtVarDecl{*index, IrTypes::intType(), make(arena, IrExprIntLiteral{0}), std::nullopt, true}));
        std::vector<IrStmt> loopBody{bind};
        loopBody.insert(loopBody.end(), body.begin(), body.end());
        if (index) {
            loopBody.push_back(make(arena, IrStmtAssignment{*index, make(arena, IrExprBinary{var(*index, IrTypes::intType()), IrBinaryOp::ADD,
                                                                                           make(arena, IrExprIntLiteral{1}), IrTypes::intType()})}));
        }
        scope.push_back(make(arena, IrStmtWhile{cond, std::move(loopBody), stmt.label}));
        return make(arena, IrStmtScope{std::move(scope)});
    }
    if (IrType element = indexedElementType(arena, table, iterableType)) return lowerIndexedWalk(stmt, iterable, element, owned);
    IrType elemType = IrTypes::any();
    if (const IrTypeArray* a = irAs<IrTypeArray>(iterableType)) elemType = a->element;
    else if (const IrTypeSet* s = irAs<IrTypeSet>(iterableType)) elemType = s->element;
    table.pushScope();
    pushNameScope();
    std::string elem = registerLocal(stmt.name);
    table.defineVariable(variable(stmt.name, elemType, false));
    TypeRef savedElementRef = declareAs(stmt.name, elementRefOf(declaredRefOf(stmt.iterable)));
    std::optional<std::string> index;
    if (stmt.indexName) {
        index = registerLocal(*stmt.indexName);
        table.defineVariable(variable(*stmt.indexName, IrTypes::intType(), false));
    }
    std::vector<IrStmt> body = lowerBody(stmt.body);
    declareAs(stmt.name, savedElementRef);
    popNameScope();
    table.popScope();
    return make(arena, IrStmtForEach{elem, iterable, std::move(body), index, stmt.label, owned});
}

/**
 * Whether a `when` over [scrutinee] has an `is` pattern that is a condition rather than a test of the value itself: its type
 * answers it, it may be null, or it is made here and has to be read once.
 */
bool IrGenerator::asksKnownType(const StmtWhen& stmt, const IrExpr& scrutinee) {
    // Its patterns are conditions already.
    if (const ExprBoolLiteral* always = as<ExprBoolLiteral>(stmt.scrutinee); always && always->value) return false;
    bool asks = false;
    IrType held = heldType(stmt.scrutinee, scrutinee);
    for (const WhenBranch& branch : stmt.branches) {
        for (const Expr& pattern : branch.patterns) {
            const ExprIsCheck* check = as<ExprIsCheck>(pattern);
            if (!check) continue;
            const IrExprCall* asked = as<IrExprCall>(isOf(scrutinee, held, table.canonicalTypeName(check->typeName)));
            asks = asks || !readsPlace(scrutinee) || !asked || asked->name != "__isCheck";
        }
    }
    return asks;
}

/**
 * A `when` over a value of a type parameter: `when { x == a, x == b { … } }`, each
 * pattern compared by the concrete type's own `==`. The value is read once.
 */
IrStmt IrGenerator::lowerDescribedWhen(const StmtWhen& stmt) {
    table.pushScope();
    pushNameScope();
    struct Restore {
        IrGenerator& self;
        ~Restore() {
            self.popNameScope();
            self.table.popScope();
        }
    } restore{*this};
    std::vector<IrStmt> out;
    Expr subject = stmt.scrutinee;
    while (const ExprGrouping* g = as<ExprGrouping>(subject)) subject = g->expr;
    if (!is<ExprIdentifier>(subject)) {
        const std::string name = "__subject";
        IrExpr value = lowerExpr(subject);
        declaredRefs.set(name, declaredRefOf(subject));
        bool owns = ownsBinding(TypeAnnotation{}, subject, value);
        out.push_back(make(arena, IrStmtFinDecl{registerLocal(name), typeOf(value), value, std::nullopt, false, owns}));
        VariableSymbol held = variable(name, typeOf(value), false);
        held.holds = heldType(subject, value);
        table.defineVariable(held);
        subject = make(arena, ExprIdentifier{name, stmt.line, stmt.column});
    }
    StmtWhen conditions = stmt;
    conditions.scrutinee = make(arena, ExprBoolLiteral{true, stmt.line, stmt.column});
    for (WhenBranch& branch : conditions.branches) {
        for (Expr& pattern : branch.patterns) {
            if (const ExprIsCheck* check = as<ExprIsCheck>(pattern)) {
                ExprIsCheck asked = *check;
                asked.expr = subject;
                pattern = make(arena, std::move(asked));
            } else {
                pattern = make(arena, ExprBinary{subject, TokenType::EQUAL_EQUAL, pattern, stmt.line, stmt.column});
            }
        }
    }
    IrStmt lowered = lowerStmt(make(arena, std::move(conditions)));
    if (out.empty()) return lowered;
    out.push_back(lowered);
    return make(arena, IrStmtScope{std::move(out)});
}

}  // namespace azora
