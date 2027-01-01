// TypeResolver: : bodies and
// statements, literal widths of `Byte(4)`, `.[…; count]` repetitions.
#include "semantic/type_resolver.h"

#include "base/collections.h"
#include "base/failure.h"
#include "base/text.h"
#include "frontend/ast_util.h"
#include "ir/mangling.h"
#include "semantic/spec_members.h"
#include "semantic/member_types.h"
#include "semantic/optional_narrowing.h"
#include "semantic/slot_patterns.h"

#include <algorithm>
#include <unordered_set>

namespace azora {

namespace {

/** The loop variable [name] of [type]: rebindable never, its value as [valueMutable] says, a reference as [declaredRef] says. */
VariableSymbol loopSymbol(const std::string& name, const IrType& type, bool valueMutable, const TypeRef& declaredRef = TypeRef{}) {
    VariableSymbol symbol;
    symbol.name = name;
    symbol.type = type;
    symbol.mutable_ = false;
    symbol.valueMutable = valueMutable;
    symbol.loopVariable = true;
    symbol.declaredRef = declaredRef;
    return symbol;
}

}  // namespace

namespace {

/** Whether nothing of the block comes after [stmt]: the loop around it is left, or the function. */
bool leavesLoop(const Stmt& stmt) {
    switch (stmt.kind()) {
        case StmtKind::Break:
        case StmtKind::Return:
        case StmtKind::Throw:
        case StmtKind::Panic:
            return true;
        default:
            return false;
    }
}

}  // namespace

void TypeResolver::resolveInOrder(const std::vector<Stmt>& stmts, const IrType& returnType) {
    // The last of a block's statements that leaves it, and the loop around: what stands before it runs once.
    size_t leave = stmts.size();
    while (leave > 0 && !leavesLoop(stmts[leave - 1])) leave--;
    for (size_t i = 0; i < stmts.size(); i++) {
        if (i < leave) leavingBlocks++;
        resolveStmt(stmts[i], returnType);
        if (i < leave) leavingBlocks--;
        if (is<StmtReturn>(stmts[i]) || is<StmtThrow>(stmts[i]) || is<StmtPanic>(stmts[i])) {
            pathEnds = true;
            for (WalkedArray& walked : walkedArrays) walked.returns = walked.returns || !is<StmtPanic>(stmts[i]);
        }
    }
}

void TypeResolver::resolveBody(const std::vector<Stmt>& stmts, const IrType& returnType) {
    bool hasScopes = std::any_of(stmts.begin(), stmts.end(), [](const Stmt& s) {
        const StmtScope* scope = as<StmtScope>(s);
        return scope && scope->shared;
    });

    if (!hasScopes) {
        resolveInOrder(stmts, returnType);
        return;
    }

    // Bindings that persist from one scope block to the next.
    VariableScope scopeScope;

    for (const Stmt& stmt : stmts) {
        const StmtScope* scope = as<StmtScope>(stmt);
        if (scope && scope->shared) {
            table.pushScope();
            for (const auto& entry : scopeScope) table.defineVariable(entry.second);
            // `scope unsafe { }` is still the boundary it was; sharing the
            // scope must not quietly drop the opt-in.
            bool savedUnsafe = unsafeContext;
            if (scope->unsafe) unsafeContext = true;
            resolveInOrder(scope->body, returnType);
            unsafeContext = savedUnsafe;
            table.exportCurrentScope(scopeScope);
            table.popScope();
        } else {
            resolveStmt(stmt, returnType);
        }
    }
}

void TypeResolver::resolveStmt(const Stmt& stmt, const IrType& returnType) {
    // A borrow passed straight to a call ends when the statement does.
    // Bindings claim theirs first, in resolveBinding.
    pendingBorrows.clear();
    // What a statement's own blocks proved ends with it; only an `if` that
    // cannot fall through one way proves something for the rest of the block
    // (TYPE_DIP §2.1).
    OrderedMap<std::string, const VariableSymbol*> saved = narrowed;
    resolveStmtInner(stmt, returnType);
    if (const StmtIf* branch = as<StmtIf>(stmt)) {
        for (const auto& [name, symbol] : narrowedAfter(*branch)) saved.set(name, symbol);
    }
    narrowed = std::move(saved);
    pendingBorrows.clear();
}

OrderedMap<std::string, const VariableSymbol*> TypeResolver::narrowedAfter(const StmtIf& stmt) {
    bool thenExits = OptionalNarrowing::exits(stmt.thenBranch);
    bool elseExits = stmt.elseBranch ? OptionalNarrowing::exits(*stmt.elseBranch) : false;
    if (thenExits && !elseExits) return narrowedBy(stmt.condition, false);
    if (elseExits && !thenExits) return narrowedBy(stmt.condition, true);
    return {};
}

void TypeResolver::resolveStmtInner(const Stmt& stmt, const IrType& returnType) {
    switch (stmt.kind()) {
        case StmtKind::Import: break;  // resolved by library injection before semantics
        // `var` and `val` both rebind; only `var` may be mutated through.
        case StmtKind::VarDecl: {
            const StmtVarDecl& s = cast<StmtVarDecl>(stmt);
            if (s.late) {
                resolveLateBinding(s);
                break;
            }
            resolveBinding(s.name, s.type, s.initializer, s.line, true, s.valueMutable, s.lazy);
            break;
        }
        case StmtKind::RemDecl: {
            const StmtRemDecl& s = cast<StmtRemDecl>(stmt);
            if (!reactiveContext) {
                errors.push_back("line " + str(s.line) + ": '" + spelling(s.kind) + "' requires a 'react func' or 'react async func'");
            }
            resolveBinding(s.name, s.type, s.initializer, s.line, nameRebindable(s.binding), valueMutable(s.binding), true);
            break;
        }
        case StmtKind::Effect: {
            const StmtEffect& s = cast<StmtEffect>(stmt);
            if (!reactiveContext) errors.push_back("line " + str(s.line) + ": 'effect' requires a 'react func' or 'react async func'");
            if (s.dependencies) {
                for (const Expr& dependency : *s.dependencies) resolveExpr(dependency);
            }
            resolveBody(s.body, returnType);
            break;
        }
        case StmtKind::UsingContext: {
            const StmtUsingContext& s = cast<StmtUsingContext>(stmt);
            std::vector<std::pair<Expr, IrType>> values;
            for (const Expr& value : s.values) {
                if (IrType type = resolveExpr(value)) values.emplace_back(value, type);
            }
            contextualValues.push_back(ContextFrame{std::move(values), true});
            table.pushScope();
            resolveBody(s.body, returnType);
            table.popScope();
            contextualValues.pop_back();
            break;
        }
        case StmtKind::FinDecl: {
            const StmtFinDecl& s = cast<StmtFinDecl>(stmt);
            resolveBinding(s.name, s.type, s.initializer, s.line, false, false, s.lazy, s.synthesized);
            break;
        }
        case StmtKind::Assignment: {
            const StmtAssignment& s = cast<StmtAssignment>(stmt);
            checkCapture(s.name, s.line);
            const VariableSymbol* varSym = table.lookupVariable(s.name);
            if (!varSym) {
                reportUndefined(s.name, SemanticSymbolNamespace::VALUE, s.line, s.column, u16len(s.name));
                return;
            }
            if (varSym->loopVariable) {
                errors.push_back(loopVariableWrite(s.name, s.line));
                return;
            }
            if (!varSym->mutable_) {
                // A `let`/`fin` that gave its value away can never receive
                // another, so it stays unusable for the rest of its scope.
                errors.push_back("line " + str(s.line) + ": cannot reassign immutable binding '" + s.name + "'");
                return;
            }
            if (varSym->shownPlace) {
                errors.push_back("line " + str(s.line) + ": cannot replace '" + s.name + "' - it names the program's one '" + shown(varSym->type) + "' ('" +
                                 *varSym->shownPlace + "'), which stays where it is; change its fields, or give the new value a name of its own");
                return;
            }
            if (!s.compoundOp && frozenBySharedBorrow(*varSym, s.line, "replace")) return;

            // `var`/`val` may be rebound after a move, which makes the name
            // usable again - the ownership model's whole distinction between
            // the rebindable and fixed keywords after a `take`. The value is
            // read first, so `acc = f(take acc)` gives the old value away and
            // then binds the new one.
            bool rebinds = !isBoundInsideCurrentLambda(s.name);
            // `a += b` on a type that declares an in-place `oper+=` never
            // becomes `a = a + b`, so checking the desugaring would demand an
            // `oper+` the type is entitled not to have. The lowerer makes the
            // same decision from the same table.
            if (resolvesInPlace(s.compoundOp, s.value, varSym->type)) {
                if (rebinds) placeRestored(s.name);
                return;
            }
            // What a branch of a `when` gives the binding that waits for its value.
            auto waiting = lateValues.find(varSym);
            LateValue* late = waiting == lateValues.end() ? nullptr : &waiting->second;
            // `total += 1 << 70` - the operand meets the target's value, as in `total + (1 << 70)`.
            if (s.compoundOp) {
                seedLiteralWidth(s.value, varSym->type);
            } else if (!late) {
                seedExpectedValue(s.value, varSym->type);
            }
            IrType valueType = late ? resolveLateValue(*late, *varSym, s.value) : resolveExpr(s.value);
            if (rebinds) placeRestored(s.name);
            if (!valueType) return;
            if (late && !checkGivenOut(*late, s)) return;
            // Replacing an owner's value hands it the new one. A borrow binding
            // (`var x: T& = …`) is re-pointed instead: nothing moves. An `x: T!`
            // parameter is the caller's place, which the new value goes into.
            bool borrowBinding = varSym->sharedBorrow || (late && late->lent) ||
                                 std::find(borrowBindings.begin(), borrowBindings.end(), varSym) != borrowBindings.end();
            if (borrowedNames.contains(s.name)) checkReplacedParameter(s, varSym->type);
            if (!walkedArrays.empty() && !s.compoundOp) checkNotWalked(std::vector<std::string>{s.name}, "replace", s.line);
            if (!s.compoundOp && !borrowBinding) {
                if (lentOrNone(varSym->declaredRef)) checkOnlyShown(s.value, varSym->declaredRef, s.name, s.line);
                checkByValueTransfer(s.value, valueType, s.line, false, s.name, std::nullopt, false, false, false, lentOrNone(varSym->declaredRef));
            }
            rememberClosureBorrows(varSym, s.value, true);
            // A borrow binding borrows something else from here on; any other place is given another value.
            if (!borrowBinding) variableReplaced(s.name, varSym->type, s.line);
            // After its `when`, a value may be what any of the branches gave.
            holdBorrow(s.name, late ? late->places : placesHeldBy(s.value, borrowBinding));
            boundAgain(s.name, s.value, borrowBinding || (lentOrNone(varSym->declaredRef) && !borrowedNames.contains(s.name)), s.line);
            if (table.variableScopeIndex(s.name) == 0) checkEscapingValue(s.value, "is stored in global storage");
            if ((varSym->nonNullGeneric && irIs<IrTypeNullable>(valueType)) ||
                !isCompatible(varSym->type, adoptLiteralType(s.value, valueType, varSym->type))) {
                errors.push_back("line " + str(s.line) + ": " +
                                 (late ? "this branch of the 'when' gives " + shown(valueType) + ", and its value is " + shown(varSym->type)
                                       : "cannot assign " + toString(valueType) + " to '" + s.name + "' of type " + toString(varSym->type)));
            }
            break;
        }
        case StmtKind::LetDecl: {
            const StmtLetDecl& s = cast<StmtLetDecl>(stmt);
            resolveBinding(s.name, s.type, s.initializer, s.line, false, true, s.lazy);
            if (startsWith(s.name, "__place_") && lentBorrow(s.initializer)) {
                if (HeldBorrow* borrow = held.borrows.get(ownerOf(table.lookupVariable(s.name)))) borrow->spelling = borrowSpelling(s.initializer);
            }
            break;
        }
        case StmtKind::DeepInlineBlock:
            errors.push_back("line " + str(cast<StmtDeepInlineBlock>(stmt).line) + ": deepinline block could not be evaluated at compile time");
            break;
        case StmtKind::NoInline: resolveStmt(cast<StmtNoInline>(stmt).stmt, returnType); break;
        case StmtKind::InlineBlock:
            errors.push_back("line " + str(cast<StmtInlineBlock>(stmt).line) + ": inline block could not be evaluated at compile time");
            break;
        case StmtKind::InlineFin: {
            const StmtInlineFin& s = cast<StmtInlineFin>(stmt);
            errors.push_back("line " + str(s.line) + ": inline fin '" + s.name + "' could not be evaluated at compile time");
            break;
        }
        case StmtKind::InlineLet: {
            const StmtInlineLet& s = cast<StmtInlineLet>(stmt);
            errors.push_back("line " + str(s.line) + ": inline let '" + s.name + "' could not be evaluated at compile time");
            break;
        }
        case StmtKind::InlineVar: {
            const StmtInlineVar& s = cast<StmtInlineVar>(stmt);
            errors.push_back("line " + str(s.line) + ": inline var '" + s.name + "' could not be evaluated at compile time");
            break;
        }
        case StmtKind::InlineAssignment: {
            const StmtInlineAssignment& s = cast<StmtInlineAssignment>(stmt);
            errors.push_back("line " + str(s.line) + ": inline assignment '" + s.name + "' could not be evaluated at compile time");
            break;
        }
        case StmtKind::Return: {
            const StmtReturn& s = cast<StmtReturn>(stmt);
            if (!s.value) {
                if (!irEquals(returnType, IrTypes::unit())) {
                    errors.push_back("line " + str(s.line) + ": missing return value, expected " + toString(returnType));
                }
                break;
            }
            // `return Other.X` where the function fails only with other sets: the
            // parser left it a return because it names no declared set.
            if (std::optional<std::string> returnedSet = failSetOf(s.value);
                returnedSet && declaredFailSets && !contains(*declaredFailSets, *returnedSet)) {
                errors.push_back("line " + str(s.line) + ": function declares '" + declaredFailText() +
                                 "' but returns an error from '" + setName(*returnedSet) + "'");
                break;
            }
            // `return .()` / `return .Name` - the function's declared return
            // type is what the dot means, and it is already written above the
            // body. Resolved once: `return .(…, take items)` reads its
            // arguments, and reading them twice would read a taken value.
            IrType inferred;
            if (const ExprInferredMember* member = as<ExprInferredMember>(s.value)) {
                inferred = resolveInferredMember(*member, returnType);
                if (!inferred) return;
            } else {
                seedExpectedValue(s.value, returnType);
            }
            // The returned field of a by-value parameter leaves its owner. Use
            // the normal take path so borrowed roots, destructors and deferred
            // uses are checked and the remaining fields still get dropped.
            if (const auto* field = as<ExprMember>(s.value); field && !lambdaReturnTypes && !returnsBorrow) {
                const auto* id = as<ExprIdentifier>(field->target);
                const auto* root = id ? table.lookupVariable(id->name) : nullptr;
                auto given = givenParameters.find(root);
                const auto* pack = root ? irAs<IrTypeNamed>(root->type) : nullptr;
                const auto* definition = pack ? table.lookupStruct(pack->name) : nullptr;
                const auto* member = definition ? definition->field(field->name) : nullptr;
                if (member && given != givenParameters.end() && given->second.whole == root && !lentOrNone(member->typeRef) &&
                    !table.lookupMethod(pack->name, "dtor") && !rootIsBorrowed(id->name) &&
                    (placeTypeParam(s.value) || !copiedByValue(returnType))) {
                    cast<StmtReturn>(stmt).value = make(arena, ExprIsolated{s.value, field->line, field->column, field->length, OwnershipOp::TAKE});
                }
            }
            checkReturnedOrigin(s.value, s.line);
            // Returning a closure is one of the four ways it escapes: the
            // scope it captured from is gone by the time it is called.
            IrType valueType = inferred ? inferred : resolveExpr(s.value);
            if (!valueType) return;
            checkEscapingValue(s.value, "is returned");
            checkReturnedBorrow(s.value, valueType, s.line);
            if (lambdaReturnTypes || !returnsBorrow) {
                std::vector<std::pair<Expr, IrType>> branches = typedBranches(s.value, valueType);
                if (branches.size() > 1) noteErasedCopy(valueType);
                for (const auto& [branch, type] : branches) {
                    if (lambdaReturnTypes) {
                        // A closure infers its result, but cannot infer ownership of a borrowed parameter.
                        std::optional<std::string> root = borrowRoot(branch);
                        if (!root || !borrowedNames.contains(*root)) continue;
                    }
                    checkReturnedPlace(branch, type, s.line);
                }
            }
            if (lambdaReturnTypes) {
                // Inferring a lambda's return type - record it, skip declared-type checking.
                lambdaReturnTypes->push_back(valueType);
            } else if ((nonNullGenericReturn && irIs<IrTypeNullable>(valueType)) ||
                       !isCompatible(returnType, adoptLiteralType(s.value, valueType, returnType))) {
                if (undeclaredReturnOf && irEquals(returnType, IrTypes::unit())) {
                    errors.push_back("line " + str(s.line) + ": '" + *undeclaredReturnOf + "' returns " + toString(valueType) +
                                     " but declares no return type - an omitted return type means Unit, it is not inferred; declare it as ': " +
                                     toString(valueType) + "'");
                } else {
                    errors.push_back("line " + str(s.line) + ": return type mismatch: expected " + shown(returnType) + " but got " +
                                     shown(valueType) + conformanceNote(returnType, valueType));
                }
            }
            break;
        }
        case StmtKind::ExprStmt: {
            const Expr& expr = cast<StmtExprStmt>(stmt).expr;
            const ExprIncDec* step = as<ExprIncDec>(expr);
            changesOnly(step ? step->target : Expr{}, [&] { resolveExpr(expr); });
            break;
        }
        case StmtKind::If: {
            const StmtIf& s = cast<StmtIf>(stmt);
            IrType condType = resolveExpr(s.condition);
            if (!condType) return;
            if (!irEquals(condType, IrTypes::boolean())) {
                errors.push_back("line " + str(s.line) + ": if condition must be Bool, got " + toString(condType));
            }
            table.pushScope();
            std::vector<Branch> ways;
            ways.push_back(narrowing(s.condition, true, [&] {
                return inBranch([&] {
                    resolveInOrder(s.thenBranch, returnType);
                });
            }));
            table.popScope();
            if (s.elseBranch) {
                table.pushScope();
                ways.push_back(narrowing(s.condition, false, [&] {
                    return inBranch([&] {
                        resolveInOrder(*s.elseBranch, returnType);
                    });
                }));
                table.popScope();
            }
            goOnFrom(ways, s.elseBranch.has_value());
            break;
        }
        case StmtKind::InlineIf:
            // One that asks about a type parameter is answered in each place the function is put in.
            if (inInlineFunction && !currentFuncTypeParams.empty()) break;
            errors.push_back("line " + str(cast<StmtInlineIf>(stmt).line) + ": inline if condition could not be evaluated at compile time");
            break;
        case StmtKind::InlineFor:
            errors.push_back("line " + str(cast<StmtInlineFor>(stmt).line) + ": inline for range could not be evaluated at compile time");
            break;
        case StmtKind::DeepInlineIf:
            errors.push_back("line " + str(cast<StmtDeepInlineIf>(stmt).line) + ": deepinline if condition could not be evaluated at compile time");
            break;
        case StmtKind::Scope: {
            const StmtScope& s = cast<StmtScope>(stmt);
            table.pushScope();
            bool savedUnsafe = unsafeContext;
            if (s.unsafe) unsafeContext = true;
            resolveBody(s.body, returnType);
            unsafeContext = savedUnsafe;
            table.popScope();
            break;
        }
        case StmtKind::Assert: {
            const StmtAssert& s = cast<StmtAssert>(stmt);
            IrType condType = resolveExpr(s.condition);
            if (!condType) return;
            if (!irEquals(condType, IrTypes::boolean())) {
                errors.push_back("line " + str(s.line) + ": assert condition must be Bool, got " + toString(condType));
            }
            IrType msgType = resolveExpr(s.message);
            if (!msgType) return;
            if (!irEquals(msgType, IrTypes::string())) {
                errors.push_back("line " + str(s.line) + ": assert message must be String, got " + toString(msgType));
            }
            break;
        }
        case StmtKind::Trace: {
            const StmtTrace& s = cast<StmtTrace>(stmt);
            Expr level = s.level ? s.level : defaultTraceLevel(s.line);
            IrType levelType = resolveExpr(level);
            if (!levelType) return;
            if (!irEquals(levelType, make(arena, IrTypeNamed{"LogLevel"}))) {
                errors.push_back("line " + str(s.line) + ": trace level must be LogLevel, got " + toString(levelType));
            }
            IrType msgType = resolveExpr(s.message);
            if (!msgType) return;
            if (!irEquals(msgType, IrTypes::string())) {
                errors.push_back("line " + str(s.line) + ": trace message must be String, got " + toString(msgType));
            }
            break;
        }
        case StmtKind::While: {
            const StmtWhile& s = cast<StmtWhile>(stmt);
            IrType condType = resolveExpr(s.condition);
            if (condType && !irEquals(condType, IrTypes::boolean())) {
                errors.push_back("line " + str(s.line) + ": while condition must be Bool, got " + toString(condType));
            }
            table.pushScope();
            narrowing(s.condition, true, [&] { inLoop(s.label, [&] { resolveBody(s.body, returnType); }, s.condition); });
            table.popScope();
            break;
        }
        case StmtKind::For: resolveFor(cast<StmtFor>(stmt), returnType); break;
        case StmtKind::Loop: {
            const StmtLoop& s = cast<StmtLoop>(stmt);
            // `loop xs by 5.seconds { … }` waits between passes, and waiting
            // means suspending. In a plain function there is nothing to
            // suspend - the wait would block whoever called it - so the form
            // is only meaningful where suspension is.
            if (s.everySeconds && !asyncContext) {
                errors.push_back("line " + str(s.line) +
                                 ": 'loop … by …' waits between passes, which suspends - declare the function 'async func' (or 'react async func')");
            }
            if (s.everySeconds) resolveExpr(s.everySeconds);
            table.pushScope();
            inLoop(s.label, [&] { resolveBody(s.body, returnType); });
            table.popScope();
            break;
        }
        case StmtKind::Break: {
            const StmtBreak& s = cast<StmtBreak>(stmt);
            if (s.value) {
                resolveExpr(s.value);
                errors.push_back("line " + str(s.line) +
                                 ": a break value is only valid in a for-expression; use 'break value' inside 'for … else …'");
            } else {
                checkLeavesLoop("break", s.label, s.line);
                jumps(true, s.label);
            }
            break;
        }
        case StmtKind::Continue: {
            const StmtContinue& s = cast<StmtContinue>(stmt);
            checkLeavesLoop("continue", s.label, s.line);
            jumps(false, s.label);
            break;
        }
        case StmtKind::Exchange: resolveExchange(cast<StmtExchange>(stmt)); break;
        case StmtKind::IndexAssign: {
            const StmtIndexAssign& s = cast<StmtIndexAssign>(stmt);
            changesOnly(s.target, [&] { resolveIndexAssign(s); });
            break;
        }
        case StmtKind::DerefAssign: {
            const StmtDerefAssign& s = cast<StmtDerefAssign>(stmt);
            IrType target = resolveExpr(s.target);
            if (!target) return;
            const IrTypePointer* pointer = irAs<IrTypePointer>(target);
            if (!pointer) {
                errors.push_back("line " + str(s.line) + ": cannot dereference-assign to " + toString(target) + " (not a pointer)");
                return;
            }
            seedExpectedValue(s.value, pointer->inner);
            IrType valueType = resolveExpr(s.value);
            if (!valueType) return;
            if (!isCompatible(pointer->inner, adoptLiteralType(s.value, valueType, pointer->inner))) {
                errors.push_back("line " + str(s.line) + ": cannot assign " + toString(valueType) + " through pointer to " +
                                 toString(pointer->inner));
            }
            // `p.^ = v` writes through the pointer, which a `T*` does not permit.
            // The sigil at the write site already says which one this is.
            if (!pointer->mutable_) {
                errors.push_back("line " + str(s.line) + ": cannot write through '" + toString(target) +
                                 "' - a read-only pointer. Allocate it with 'alloc^' to get a '" + toString(pointer->inner) + "^'");
            }
            break;
        }
        case StmtKind::MemberAssign: {
            const StmtMemberAssign& s = cast<StmtMemberAssign>(stmt);
            changesOnly(s.target, [&] { resolveMemberAssign(s); });
            break;
        }
        case StmtKind::When: resolveWhenStmt(cast<StmtWhen>(stmt), returnType); break;
        case StmtKind::Throw: {
            const StmtThrow& s = cast<StmtThrow>(stmt);
            resolveExpr(s.value);
            // `T!E` enforcement: a thrown error variant must belong to the declared set E.
            std::optional<std::string> thrownSet = failSetOf(s.value);
            if (thrownSet && declaredFailSets && !contains(*declaredFailSets, *thrownSet)) {
                errors.push_back("line " + str(s.line) + ": function declares '" + declaredFailText() +
                                 "' but throws error from '" + setName(*thrownSet) + "'");
            }
            break;
        }
        case StmtKind::Panic: resolveExpr(cast<StmtPanic>(stmt).message); break;
        case StmtKind::Yield: resolveExpr(cast<StmtYield>(stmt).value); break;
        case StmtKind::Try: {
            const StmtTry& s = cast<StmtTry>(stmt);
            table.pushScope();
            withFailures(Failures::HANDLED, [&] { resolveBody(s.body, returnType); });
            table.popScope();
            if (s.catchBody) {
                table.pushScope();
                if (s.catchName) {
                    VariableSymbol caught;
                    caught.name = *s.catchName;
                    caught.type = IrTypes::any();
                    caught.mutable_ = false;
                    table.defineVariable(std::move(caught));
                }
                resolveBody(*s.catchBody, returnType);
                table.popScope();
            }
            break;
        }
        case StmtKind::Defer: {
            table.pushScope();
            held.uses.emplace_back();
            resolveBody(cast<StmtDefer>(stmt).body, returnType);
            for (const auto& [symbol, line] : held.uses.back().lines) held.deferred.set(symbol, line);
            held.uses.pop_back();
            table.popScope();
            break;
        }
        case StmtKind::InlineAssert:
            errors.push_back("line " + str(cast<StmtInlineAssert>(stmt).line) + ": inline assert could not be evaluated at compile time");
            break;
        case StmtKind::InlineTrace:
            errors.push_back("line " + str(cast<StmtInlineTrace>(stmt).line) + ": inline trace could not be evaluated at compile time");
            break;
        case StmtKind::None: failCast("Stmt");
    }
}

/** `for` statements. */
void TypeResolver::resolveFor(const StmtFor& stmt, const IrType& returnType) {
    auto defineIndex = [&] {
        if (stmt.indexName) table.defineVariable(loopSymbol(*stmt.indexName, IrTypes::intType(), false));
    };
    if (is<ExprRange>(stmt.iterable)) {
        IrType row = resolveWalk(stmt, stmt.iterable);
        if (!row) return;
        table.pushScope();
        // Fixed like every other loop's row: the counter is the loop's, and
        // writing the binding never advanced it.
        IrType rowType = loopRowType(stmt, row);
        TypeRef declared = isErased(row) ? table.lookupRangeBounds(stmt.iterable) : TypeRef{};
        table.defineVariable(loopSymbol(stmt.name, rowType, false, declared));
        defineIndex();
        inLoop(stmt.label, [&] { resolveBody(stmt.body, returnType); });
        table.popScope();
        return;
    }
    IrType iterType = resolveExpr(stmt.iterable);
    if (!iterType) return;
    // The row of an array, or of what lends its elements by position, is one of them.
    std::vector<HeldPlace> rows = placesOf(stmt.iterable);
    for (HeldPlace& row : rows) {
        if (!row.inside) row.steps.push_back("[]");
        row.inside = row.inside || irIs<IrTypeNamed>(iterType);
    }
    // A range value walks as its literal would (RANGE_DIP §6).
    IrType rangeBound;
    if (const IrTypeNamed* named = irAs<IrTypeNamed>(iterType)) {
        if (substringAfterLast(named->name, "__") == Intrinsics::RANGE && named->args.size() == 1) rangeBound = named->args[0];
    }
    if (rangeBound) {
        std::optional<std::pair<IrType, std::optional<std::string>>> walk = resolveRangeValueWalk(stmt, rangeBound);
        if (!walk) return;
        table.pushScope();
        IrType rowType = loopRowType(stmt, walk->first);
        TypeRef declared = walk->second ? TypeRef(make(arena, TypeRefNamed{*walk->second})) : TypeRef{};
        table.defineVariable(loopSymbol(stmt.name, rowType, false, declared));
        defineIndex();
        inLoop(stmt.label, [&] { resolveBody(stmt.body, returnType); });
        table.popScope();
        return;
    }
    // An iterator walks itself: it says when there is a row and what the row
    // is, which is all `for` needs.
    IrType walked;
    if (const IrTypeNamed* named = irAs<IrTypeNamed>(iterType)) {
        if (std::optional<std::string> next = table.lookupMethod(named->name, "next")) {
            const FunctionSymbol* function = table.lookupFunction(*next);
            if (function && table.lookupMethod(named->name, "hasNext")) walked = function->returnType;
        }
    }
    if (walked) {
        table.pushScope();
        table.defineVariable(loopSymbol(stmt.name, loopRowType(stmt, walked), true));
        const FunctionSymbol* next = table.lookupFunction(*table.lookupMethod(irCast<IrTypeNamed>(iterType).name, "next"));
        if (lentOrNone(next->returnTypeRef)) rememberPart(stmt.name, stmt.iterable, true);
        defineIndex();
        inLoop(stmt.label, [&] { resolveBody(stmt.body, returnType); });
        table.popScope();
        return;
    }
    // A collection that says it is `Indexed` walks by position.
    IrType positional = indexedElementType(arena, table, iterType);
    if (positional) {
        table.pushScope();
        table.defineVariable(loopSymbol(stmt.name, loopRowType(stmt, positional), true));
        rememberPart(stmt.name, stmt.iterable, false);
        holdBorrow(stmt.name, std::move(rows));
        defineIndex();
        // Such a collection lends an element at a time, and goes on owning it.
        int32_t taken = takenOf(stmt.name, [&] { inLoop(stmt.label, [&] { resolveBody(stmt.body, returnType); }); });
        table.popScope();
        if (taken && leavesItsPlace(positional)) {
            errors.push_back("line " + str(taken) + ": cannot take '" + stmt.name + "' - " + shown(iterType) +
                             " only lends its elements to the loop; remove them from it instead, or give away a copy with '" + stmt.name + ".clone()'");
        }
        return;
    }
    if (!irIs<IrTypeArray>(iterType) && !irIs<IrTypeSet>(iterType)) {
        errors.push_back("line " + str(stmt.line) + ": for loop iterable must be a range, an array, an iterator, or an Indexed collection, got " +
                         shown(iterType));
        return;
    }
    table.pushScope();
    IrType elementType = irIs<IrTypeArray>(iterType) ? irCast<IrTypeArray>(iterType).element : irCast<IrTypeSet>(iterType).element;
    table.defineVariable(loopSymbol(stmt.name, loopRowType(stmt, elementType), true));
    const TypeRefArray* declared = as<TypeRefArray>(unborrowed(declaredRefOf(stmt.iterable)));
    rememberPart(stmt.name, stmt.iterable, declared && lentOrNone(declared->element));
    holdBorrow(stmt.name, std::move(rows));
    defineIndex();
    walking(stmt.iterable, stmt.name, elementType, stmt.line,
            [&] { return inLoop(stmt.label, [&] { resolveBody(stmt.body, returnType); }); });
    table.popScope();
}

void TypeResolver::changesOnly(const Expr& target, const std::function<void()>& resolve) {
    const VariableSymbol* saved = std::exchange(changing, target ? writeRoot(target) : nullptr);
    resolve();
    changing = saved;
}

/** Assignments through an index. */
void TypeResolver::resolveIndexAssign(const StmtIndexAssign& stmt) {
    if (!checkValueMutable(stmt.target, stmt.line, "assign by index")) return;
    // `p.*[i] = v` writes the i-th slot of the buffer, for the same reason
    // `p.*[i]` reads it - see [bufferPointerType].
    IrType targetType = bufferPointerType(stmt.target);
    if (!targetType) targetType = resolveExpr(stmt.target);
    if (!targetType) return;
    // `holder.items().…[i] = v`: what a member call lends is known once it resolved.
    if (refusesLentWrite(stmt.target, stmt.line, "assign by index")) return;
    // `v[i] = x` - one lane of a SIMD vector.
    if (irIs<IrTypeVector>(targetType)) {
        resolveVectorLaneStore(stmt.target, targetType, stmt.index, std::nullopt, stmt.value, stmt.line);
        return;
    }
    // A pack's own `oper[]=`, or the one a spec declares.
    if (const IrTypeNamed* named = irAs<IrTypeNamed>(targetType)) {
        IrType resolved;
        auto mangled = table.lookupMethod(named->name, "oper[]=");
        if (!mangled && SpecMembers::overloaded(table, named->name, "oper[]=")) {
            resolved = resolveExpr(stmt.index);
            if (!resolved) return;
            mangled = table.lookupOperator(named->name, "oper[]=", operandKeyOf(resolved), literalOperandOf(stmt.index));
        }
        std::optional<std::vector<IrType>> params;
        // Which of the two the operator only borrows, by their places in [params].
        OrderedSet<int32_t> lent;
        if (mangled) {
            std::vector<IrType> last;
            if (const FunctionSymbol* function = table.lookupFunction(*mangled)) {
                rememberOperator(stmt.target, *named, *function);
                FunctionSymbol member = instantiateMember(arena, table, *named, *function);
                size_t from = member.params.size() > 2 ? member.params.size() - 2 : 0;
                for (size_t i = from; i < member.params.size(); i++) {
                    int32_t parameter = (int32_t)i;
                    if (member.sharedParams.contains(parameter) || member.exclusiveParams.contains(parameter)) lent.add((int32_t)last.size());
                    last.push_back(member.params[i].second);
                }
            }
            params = std::move(last);
        } else if (const SpecMethodSig* sig = table.lookupSpecMethod(named->name, "oper[]=")) {
            params = instantiateSpecMember(arena, table, *named, *sig).paramTypes;
            for (size_t i = 0; i < sig->paramTypeRefs.size(); i++) {
                if (is<TypeRefReference>(sig->paramTypeRefs[i])) lent.add((int32_t)i);
            }
        }
        if (!params) {
            errors.push_back("line " + str(stmt.line) + ": '" + shown(targetType) + "' cannot be assigned by index - it has no 'oper[]='; write 'impl Index<…> for " +
                             named->name + " { oper[]= !.(index: …, value: …) … }'");
            return;
        }
        IrType indexParam = params->size() > 0 ? (*params)[0] : IrType{};
        IrType valueParam = params->size() > 1 ? (*params)[1] : IrType{};
        IrType indexType = subscriptArgument(stmt.index, indexParam, targetType, stmt.line, "index", resolved);
        if (!indexType) return;
        IrType valueType = subscriptArgument(stmt.value, valueParam, targetType, stmt.line, "value");
        if (!valueType) return;
        // What the operator takes by value it owns, as any call's argument.
        std::optional<std::string> place = ownedPlaceSpelling(stmt.target);
        std::string into = (place ? *place : std::string("the container")) + "[…]";
        if (!lent.contains(0)) checkByValueTransfer(stmt.index, indexType, stmt.line, false, into);
        if (!lent.contains(1)) checkByValueTransfer(stmt.value, valueType, stmt.line, false, into);
        placeChanged(ChangeKind::PASSED, stmt.target, targetType, "stores into '" + borrowSpelling(stmt.target) + "'", stmt.line);
        return;
    }
    // Map index-assign: `map[key] = value`.
    if (const IrTypeMap* map = irAs<IrTypeMap>(targetType)) {
        seedExpectedValue(stmt.index, map->key);
        seedExpectedValue(stmt.value, map->value);
        if (!resolveExpr(stmt.index)) return;
        if (!resolveExpr(stmt.value)) return;
        elementReplaced(stmt, map->value);
        return;
    }
    // Pointer index-assign: `ptr[i] = value` (C++-style *(ptr+i) = value).
    if (const IrTypePointer* pointer = irAs<IrTypePointer>(targetType)) {
        if (!pointer->mutable_) {
            errors.push_back("line " + str(stmt.line) + ": cannot write through '" + toString(targetType) + "' - use a mutable '^' pointer");
            return;
        }
        seedExpectedValue(stmt.value, pointer->inner);
        IrType indexType = resolveExpr(stmt.index);
        if (!indexType) return;
        if (!IrTypes::isInteger(indexType)) {
            errors.push_back("line " + str(stmt.line) + ": pointer index must be an integer, got " + toString(indexType));
        }
        IrType valueType = resolveExpr(stmt.value);
        if (!valueType) return;
        if (!isCompatible(pointer->inner, adoptLiteralType(stmt.value, valueType, pointer->inner))) {
            errors.push_back("line " + str(stmt.line) + ": cannot assign " + toString(valueType) + " through pointer to " + toString(pointer->inner));
        }
        return;
    }
    // Primitive set index-assign: `s[i] = value` (list-backed, by position).
    if (const IrTypeSet* set = irAs<IrTypeSet>(targetType)) {
        seedExpectedValue(stmt.value, set->element);
        if (!resolveExpr(stmt.index)) return;
        if (!resolveExpr(stmt.value)) return;
        return;
    }
    IrType indexType = resolveExpr(stmt.index);
    if (!indexType) return;
    const IrTypeArray* array = irAs<IrTypeArray>(targetType);
    if (!array) {
        errors.push_back("line " + str(stmt.line) + ": cannot index-assign to " + toString(targetType) + " (not an array)");
        return;
    }
    if (!irEquals(indexType, IrTypes::intType())) {
        errors.push_back("line " + str(stmt.line) + ": array index must be Int, got " + toString(indexType));
        return;
    }
    size_t changesBefore = held.changes.size();
    IrType valueType = resolveElement(stmt.value, array->element, "assign", "to array", stmt.line);
    if (!valueType) return;
    checkLentTarget(stmt.target, targetType, changesBefore, stmt.line);
    if (array->lent) return;
    // The array owns its elements: storing one gives it away.
    std::optional<std::string> place = ownedPlaceSpelling(stmt.target);
    checkByValueTransfer(stmt.value, valueType, stmt.line, false, (place ? *place : std::string("the array")) + "[…]");
    elementReplaced(stmt, array->element);
    std::optional<std::string> root = borrowRoot(stmt.target);
    rememberClosureBorrows(root ? table.lookupVariable(*root) : nullptr, stmt.value, true);
}

/** Assignments to a member. */
void TypeResolver::resolveMemberAssign(const StmtMemberAssign& stmt) {
    if (std::optional<std::string> unionName = unionNameOf(inferredTargetType(stmt.target))) requireUnsafeForUnion(*unionName, stmt.line);
    if (!checkValueMutable(stmt.target, stmt.line, "assign to member '" + stmt.name + "'")) return;
    size_t changesAtFirst = held.changes.size();
    IrType resolvedTarget = resolveExpr(stmt.target);
    if (!resolvedTarget) return;
    size_t changesByTarget = held.changes.size() - changesAtFirst;
    if (!walkedArrays.empty() && !stmt.compoundOp) {
        for (std::vector<std::string> place : borrowedPlaces(stmt.target)) {
            place.push_back("." + stmt.name);
            checkNotWalked(place, "replace", stmt.line);
        }
    }
    // `holder.peek().n = 6`: what a member call lends is known once it resolved.
    if (refusesLentWrite(stmt.target, stmt.line, "assign to member '" + stmt.name + "'")) return;
    const IrTypePointer* pointer = irAs<IrTypePointer>(resolvedTarget);
    if (pointer && !pointer->mutable_) {
        errors.push_back("line " + str(stmt.line) + ": cannot write through '" + toString(resolvedTarget) + "' - use a mutable '^' pointer");
        return;
    }
    // Auto-deref: assigning through a pointer writes through it (`p.v = x` == `(*p).v = x`).
    IrType targetType = pointer ? pointer->inner : resolvedTarget;
    // `v.x = 1.0` - one lane of a SIMD vector.
    if (irIs<IrTypeVector>(targetType)) {
        if (std::optional<int32_t> lane = vectorLaneNamed(stmt.name)) {
            resolveVectorLaneStore(stmt.target, targetType, Expr{}, lane, stmt.value, stmt.line);
            return;
        }
        errors.push_back("line " + str(stmt.line) + ": a " + shown(targetType) + "'s lanes are written as 'v[i]' or 'v.x', 'v.y', 'v.z', 'v.w'");
        return;
    }
    // The field states what the value must be, so a `.()` or `.Variant` on the
    // right can be read before it is resolved rather than after, when the
    // position that gave it a type is gone.
    if (const IrTypeNamed* named = irAs<IrTypeNamed>(targetType)) {
        if (const StructType* structType = table.lookupStruct(named->name)) {
            if (const StructField* field = structType->field(stmt.name)) seedExpectedValue(stmt.value, fieldTypeIn(*structType, *named, *field));
        }
    }
    size_t changesBefore = held.changes.size();
    IrType valueType = resolveExpr(stmt.value);
    if (!valueType) return;
    // `p.x = grown(xs)`: the value is worked out before it is stored through `p`.
    if (std::optional<std::string> root = borrowRoot(stmt.target); root && held.changes.size() > changesBefore) checkHeldBorrow(*root, stmt.line);
    // The value of `list.edit(0).x += n` begins with the target, read once more.
    checkLentTarget(stmt.target, resolvedTarget, changesBefore + (stmt.compoundOp ? changesByTarget : 0), stmt.line);
    const IrTypeNamed* named = irAs<IrTypeNamed>(targetType);
    if (!named) {
        errors.push_back("line " + str(stmt.line) + ": cannot assign member '" + stmt.name + "' on " + toString(targetType) + " (not a struct)");
        return;
    }
    if (stmt.name == "name" && hasEnumName(table, *named)) {
        errors.push_back("line " + str(stmt.line) + ": enum case property 'name' is read-only");
        return;
    }
    auto fieldOf = [&](const IrTypeNamed& type) -> const StructField* {
        const StructType* structType = table.lookupStruct(type.name);
        return structType ? structType->field(stmt.name) : nullptr;
    };
    const StructField* field = fieldOf(*named);
    if (!field) {
        if (const IrTypeNamed* dereferenced = userDerefType(*named)) {
            named = dereferenced;
            field = fieldOf(*named);
        }
    }
    if (!field) {
        errors.push_back("line " + str(stmt.line) + ": no member '" + stmt.name + "' on pack " + sourcePackTypeName(named->name));
        return;
    }
    const ExprIdentifier* selfTarget = as<ExprIdentifier>(stmt.target);
    if (selfTarget && selfTarget->name == "self") {
        const VariableSymbol* self = table.lookupVariable("self");
        if (self && !self->mutable_) {
            errors.push_back("line " + str(stmt.line) + ": cannot mutate '" + stmt.name + "' through a shared receiver ('&.'), declare an exclusive receiver ('!.')");
            return;
        }
    }
    if (!canAccessMember(named->name, stmt.name, field->visibility)) {
        reportInaccessible(stmt.line, "field", named->name, stmt.name, field->visibility);
        return;
    }
    if (!field->mutable_) {
        errors.push_back("line " + str(stmt.line) + ": cannot assign to immutable field '" + stmt.name + "' of struct " + named->name);
        return;
    }
    // The `rest: ArrayList<T>` of a `Many<Box>` takes an `ArrayList<Box>`.
    const StructType* owner = table.lookupStruct(named->name);
    IrType declared = owner ? fieldTypeIn(*owner, *named, *field) : field->type;
    if (!isCompatible(declared, adoptLiteralType(stmt.value, valueType, declared))) {
        errors.push_back("line " + str(stmt.line) + ": cannot assign " + shown(valueType) + " to field '" + stmt.name + "' of type " +
                         shown(declared));
    }
    // A field that owns its value takes it over (§10 "moving into an existing mutable field").
    if (lentOrNone(field->typeRef) && passingIn(stmt.value, true).temporary) {
        errors.push_back("line " + str(stmt.line) + ": cannot store a borrow of a temporary value in field '" + stmt.name + "'");
    }
    storedIn(stmt.target, passingIn(stmt.value, lentOrNone(field->typeRef) != nullptr), stmt.line);
    if (!lentOrNone(field->typeRef)) {
        fieldReplaced(stmt.target, stmt.name, declared, stmt.line);
        std::optional<std::string> owner = ownedPlaceSpelling(stmt.target);
        checkByValueTransfer(stmt.value, valueType, stmt.line, false, (owner ? *owner : std::string("the value")) + "." + stmt.name);
    }
    std::optional<std::string> root = borrowRoot(stmt.target);
    const IrTypeFunction* fieldType = irAs<IrTypeFunction>(field->type);
    if ((fieldType && fieldType->isEscaping) || (root && borrowedNames.contains(*root)) ||
        (root && table.variableScopeIndex(*root) == 0)) {
        checkEscapingValue(stmt.value, "is stored in a field that outlives the call");
    }
    rememberClosureBorrows(root ? table.lookupVariable(*root) : nullptr, stmt.value, true);
    // The field holds something again.
    if (std::optional<std::string> whole = stmt.compoundOp ? std::nullopt : movablePath(stmt.target)) placeRestored(*whole + "." + stmt.name);
}

/** `when` statements. */
void TypeResolver::resolveWhenStmt(const StmtWhen& stmt, const IrType& returnType) {
    IrType scrutineeType = resolveExpr(stmt.scrutinee);
    if (!scrutineeType) return;
    std::optional<std::string> scrutineeSlot;
    if (const IrTypeNamed* named = irAs<IrTypeNamed>(scrutineeType)) {
        if (table.lookupSlot(named->name)) scrutineeSlot = named->name;
    }
    std::vector<Branch> ways;
    for (const WhenBranch& branch : stmt.branches) {
        bool handledBySlot = false;
        for (const Expr& pattern : branch.patterns) {
            std::optional<SlotPatterns::Parts> parts = SlotPatterns::parts(pattern, scrutineeSlot);
            if (!parts) continue;
            const SlotVariants* slotVariants = table.lookupSlot(parts->slot);
            if (!slotVariants) continue;
            auto variant = std::find_if(slotVariants->begin(), slotVariants->end(),
                                        [&](const auto& entry) { return entry.first == parts->variant; });
            if (variant == slotVariants->end()) continue;
            const SlotVariant* written = slotCase(parts->slot, parts->variant);
            const TopLevelSlot* declaration = slotDeclaration(table.canonicalTypeName(parts->slot));
            const IrTypeNullable* optional = irAs<IrTypeNullable>(scrutineeType);
            const IrTypeNamed* generic = declaration && !declaration->typeParams.empty() ? irAs<IrTypeNamed>(optional ? optional->inner : scrutineeType) : nullptr;
            bool typed = generic && generic->args.size() == declaration->typeParams.size();
            if (typed && !parts->bindings.empty()) noteErasedCase(scrutineeType);
            table.pushScope();
            for (size_t i = 0; i < parts->bindings.size(); i++) {
                const ExprIdentifier* bind = as<ExprIdentifier>(parts->bindings[i]);
                if (bind && i < variant->second.size()) {
                    VariableSymbol symbol;
                    symbol.name = bind->name;
                    symbol.type = variant->second[i];
                    symbol.mutable_ = true;
                    std::optional<std::string> held = conformanceName(symbol.type);
                    // A `Maybe<Int>`'s `Some` holds an `Int`, and a `Maybe<U>`'s what the code around calls `U`.
                    if (typed && written && i < written->payloadTypes.size()) {
                        TypeRef holds = payloadIn(*declaration, *written, i, *generic, declaredRefOf(stmt.scrutinee));
                        symbol.type = resolveDeclaredType(holds);
                        held = conformanceName(symbol.type);
                        if (mentionsOwnTypeParameter(holds, currentFuncTypeParams)) {
                            symbol.declaredRef = holds;
                            const TypeRefNamed* param = as<TypeRefNamed>(holds);
                            if (param && param->args.empty()) held = param->name;
                        }
                    }
                    // A payload declared as a borrow shows somebody else's value, whoever owns the enum.
                    if (const TypeRefReference* lent = written && i < written->payloadTypes.size() ? lentOrNone(written->payloadTypes[i]) : nullptr) {
                        symbol.declaredRef = written->payloadTypes[i];
                        symbol.mutable_ = false;
                        symbol.sharedBorrow = lent->kind != RefKind::MUTABLE;
                        symbol.valueMutable = !symbol.sharedBorrow;
                        table.defineVariable(std::move(symbol));
                        rememberPart(bind->name, stmt.scrutinee, true);
                        continue;
                    }
                    // Only the enum's owner can give a payload away, and has then given a part of the enum.
                    bool own = held && currentFuncTypeParams.contains(*held);
                    if ((own || leavesItsPlace(symbol.type)) && !(held && (own ? typeParamBoundBy(*held, "Copy") : copiedByValue(symbol.type)))) {
                        symbol.shownPlace = onlyLentPlace(stmt.scrutinee);
                        if (!symbol.shownPlace) symbol.payloadOf = movablePath(stmt.scrutinee);
                    }
                    table.defineVariable(std::move(symbol));
                    rememberPart(bind->name, stmt.scrutinee, false);
                }
            }
            ways.push_back(inBranch([&] { resolveBody(branch.body, returnType); }));
            table.popScope();
            handledBySlot = true;
            break;
        }
        if (handledBySlot) continue;
        for (const Expr& pattern : branch.patterns) {
            // What is being matched is what a pattern's `.Name` belongs to -
            // the scrutinee is the type statement, so a branch never has to
            // repeat it.
            seedExpectedValue(pattern, scrutineeType);
            if (is<ExprIsCheck>(pattern) ? !resolveExpr(pattern) : !comparesWith(scrutineeType, pattern)) return;
        }
        table.pushScope();
        ways.push_back(inBranch([&] { resolveBody(branch.body, returnType); }));
        table.popScope();
    }
    if (stmt.elseBranch) {
        table.pushScope();
        ways.push_back(inBranch([&] { resolveBody(*stmt.elseBranch, returnType); }));
        table.popScope();
        goOnFrom(ways, true);
        return;
    }
    // Without an `else` the cases are all there are, which is checked below, or one of them is.
    goOnFrom(ways, true);
    std::vector<Expr> patterns;
    for (const WhenBranch& branch : stmt.branches) patterns.insert(patterns.end(), branch.patterns.begin(), branch.patterns.end());
    checkCovers(patterns, scrutineeType, stmt.line, stmt.givesValue);
}

/** Whether what a `when` looks at, a value of type [subject], can be `==` to [pattern], which is resolved; refused where it cannot. */
bool TypeResolver::comparesWith(const IrType& subject, const Expr& pattern) {
    // A plain enum case can stand for its name wherever a String is expected.
    if (irIs<IrTypeString>(subject) && isExplicitVariantReference(pattern)) {
        IrType type = resolveExpr(pattern);
        if (!type) return false;
        const IrTypeNamed* named = irAs<IrTypeNamed>(type);
        if (named && table.lookupEnum(named->name)) return true;
        return (bool)resolveBinaryType(TokenType::EQUAL_EQUAL, subject, type, pattern.line(), pattern);
    }
    // It is worked out already, so it is compared by a name of its own.
    VariableSymbol known;
    known.name = "__when_subject";
    known.type = subject;
    table.pushScope();
    table.defineVariable(std::move(known));
    Expr name = make(arena, ExprIdentifier{"__when_subject", pattern.line(), pattern.column()});
    IrType answer = resolveExpr(make(arena, ExprBinary{name, TokenType::EQUAL_EQUAL, pattern, pattern.line(), pattern.column()}));
    table.popScope();
    return (bool)answer;
}

/** Refuses [patterns], those of a `when` without an `else`, where some [subject] has no branch: any subject of one that [isValue], a case of an enum of any other. */
void TypeResolver::checkCovers(const std::vector<Expr>& patterns, const IrType& subject, int32_t line, bool isValue) {
    const IrTypeNullable* optional = irAs<IrTypeNullable>(subject);
    IrType type = optional && isValue ? optional->inner : subject;
    // A caught error has no type of its own: it is what the patterns call it, `Fault.Missing(at)`, where all name one type.
    if (irEquals(type, IrTypes::any()) && isValue) {
        std::string owner;
        bool one = !patterns.empty();
        for (const Expr& pattern : patterns) {
            std::optional<SlotPatterns::Parts> parts = SlotPatterns::parts(pattern, std::nullopt);
            const ExprMember* member = as<ExprMember>(pattern);
            const ExprIdentifier* named = member ? as<ExprIdentifier>(member->target) : nullptr;
            std::string name = parts ? parts->slot : named ? named->name : std::string();
            one = one && !name.empty() && (owner.empty() || owner == name);
            owner = name;
        }
        if (one) type = make(arena, IrTypeNamed{owner});
    }
    std::vector<std::string> all;
    if (const IrTypeNamed* named = irAs<IrTypeNamed>(type)) {
        if (const SlotVariants* slot = table.lookupSlot(named->name)) {
            for (const auto& entry : *slot) all.push_back(entry.first);
        } else if (const std::vector<std::string>* variants = table.lookupEnum(named->name)) {
            all = *variants;
        } else if (const std::vector<std::string>* cases = table.lookupFail(named->name)) {
            all = *cases;
        }
    }
    std::unordered_set<std::string> covered;
    bool yes = false, no = false, none = false;
    for (const Expr& pattern : patterns) {
        if (const ExprBoolLiteral* truth = as<ExprBoolLiteral>(pattern)) (truth->value ? yes : no) = true;
        if (is<ExprNullLiteral>(pattern)) none = true;
        else if (std::optional<std::string> name = extractVariantName(pattern, table)) covered.insert(*name);
    }
    std::vector<std::string> missing;
    for (const std::string& variant : all) {
        if (!covered.count(variant) && variant != "_") missing.push_back(variant);
    }
    if (!all.empty() && optional && !none) missing.push_back("null");
    if (!missing.empty()) {
        errors.push_back("line " + str(line) + ": non-exhaustive when: missing variants " + join(missing, ", "));
    } else if (isValue && all.empty() && !(irIs<IrTypeBool>(type) && yes && no && (!optional || none))) {
        errors.push_back("line " + str(line) + ": a 'when' used as a value needs an 'else': its branches do not cover every " + shown(subject));
    }
}

/** Checks that the branches of [choice], a `when` without an `else`, are for whatever it is asked about. */
void TypeResolver::checkCases(const ExprIfExpr& choice) {
    IrType subject = resolveExpr(choice.subject);
    if (!subject) return;
    for (size_t i = choice.cases.size() - (size_t)choice.lastCases; i < choice.cases.size(); i++) {
        const Expr& pattern = choice.cases[i];
        seedExpectedValue(pattern, subject);
        if (is<ExprIsCheck>(pattern) ? !resolveExpr(pattern) : !comparesWith(subject, pattern)) return;
    }
    checkCovers(choice.cases, subject, choice.line, true);
}

IrType TypeResolver::literalWidthOf(const ExprCall& expr) {
    if (expr.receiver || expr.args.size() != 1) return IrType{};
    // The name may be an alias: `Long` is `Int<64>`, and what says it is
    // written as a literal is the type the alias names.
    const TypeRef* alias = IrTypes::aliases().get(expr.callee);
    const TypeRefNamed* named = alias ? as<TypeRefNamed>(*alias) : nullptr;
    const StructType* structType = table.lookupStruct(named ? named->name : expr.callee);
    if (!structType || !structType->literalKind) return IrType{};
    const std::string& kind = *structType->literalKind;
    bool matches;
    const Expr& argument = expr.args[0];
    // `4` is an integer literal; whether the width that reads it is signed is
    // the width's business, not the literal's.
    if (is<ExprIntLiteral>(argument)) {
        matches = kind == Literals::INT || kind == Literals::UINT;
    } else if (is<ExprDoubleLiteral>(argument)) {
        matches = kind == Literals::REAL;
    } else {
        return IrType{};
    }
    IrType width;
    if (alias) {
        width = IrTypes::resolve(arena, *alias);
    } else if (IrTypes::isPrimitiveName(expr.callee)) {
        width = IrTypes::fromName(expr.callee);
    } else {
        width = make(arena, IrTypeNamed{expr.callee});
    }
    if (!matches) errors.push_back("line " + str(expr.line) + ": '" + expr.callee + "' is written as a " + kind + ", and this is not one");
    checkIntegerLiteral(argument, width);
    return width;
}

Expr TypeResolver::defaultTraceLevel(int32_t line) {
    const std::vector<std::string>* levels = table.lookupEnum("LogLevel");
    std::string first = levels && !levels->empty() ? levels->front() : "Debug";
    ExprMember member;
    member.target = make(arena, ExprIdentifier{"LogLevel", line});
    member.name = first;
    member.line = line;
    return make(arena, std::move(member));
}

IrType TypeResolver::resolveRepeatedConstruction(const Expr& construct, const Expr& count, int32_t line) {
    auto reject = [&](const std::string& message) {
        errors.push_back("line " + str(line) + ": " + message);
        return IrType{};
    };
    IrType countType = resolveExpr(count);
    if (!countType) return IrType{};
    if (!irEquals(countType, IrTypes::intType()) && !irEquals(countType, IrTypes::longType()))
        return reject("the repetition count must be an Int or Long, got " + shown(countType));

    const ExprAlloc* alloc = as<ExprAlloc>(construct);
    const ExprInferredMember& head = cast<ExprInferredMember>(alloc ? alloc->value : construct);
    const ExprCall* call = table.inferredConstructionCall(arena, head);
    if (!call) return reject("'.[…]' needs an expected collection or buffer type");
    auto check = [&](const Expr& argument, const IrType& expected) {
        IrType actual = resolveContextualArgument(argument, expected);
        if (!actual) return false;
        if (!isCompatible(expected, adoptLiteralType(argument, actual, expected))) {
            reject("expected " + shown(expected) + " in repeated construction, got " + shown(actual));
            return false;
        }
        checkHeldByLiteral(argument, actual);
        return true;
    };
    IrType element;
    IrType result;
    if (alloc) {
        element = repeatedElementType(alloc->value);
        result = make(arena, IrTypePointer{element, alloc->mutable_, table.lookupBufferSlots(head)});
    } else if (call->callee == Intrinsics::ARRAY) {
        element = call->typeArgs.empty() ? IrTypes::any() : IrTypes::resolve(arena, call->typeArgs.front());
        result = make(arena, IrTypeArray{element, std::nullopt});
    } else {
        IrTypeNamed owner{call->callee};
        for (const TypeRef& arg : call->typeArgs) owner.args.push_back(IrTypes::resolve(arena, arg));
        result = make(arena, owner);
        // Prefer a declared repeated constructor. A list spec can also build
        // its concrete representation from the same slots as a literal.
        std::string symbol = ctorFactorySymbol(call->callee, (int)call->args.size() + 1, true);
        if (const FunctionSymbol* factory = table.lookupFunction(symbol)) {
            if (!factoryConstraintHolds(owner, *factory, line)) return IrType{};
            FunctionSymbol typed = instantiateMember(arena, table, owner, *factory);
            for (size_t i = 0; i < call->args.size(); i++) {
                if (!check(call->args[i], typed.params.at(i).second)) return IrType{};
            }
            return result;
        }
        const FunctionSymbol* factory = table.lookupTypeStatic(owner.name, BRACKET_CONSTRUCTOR);
        if (!factory) return reject("no repeated constructor of '" + toString(result) + "' takes these arguments");
        if (!factoryConstraintHolds(owner, *factory, line)) return IrType{};
        element = literalFactoryTypes(arena, table, owner, *factory).first;
    }
    if (call->args.empty()) return result;
    Expr value = call->args.front();
    if (call->args.size() > 1) {
        const TypeRefNamed* type = as<TypeRefNamed>(typeRefOf(arena, element));
        if (!type || !table.lookupStruct(type->name)) return reject("these arguments need an element constructor");
        value = make(arena, ExprCall{type->name, call->args, line, head.column, head.length, type->args});
    }
    if (is<ExprIsolated>(value) && cast<ExprIsolated>(value).op == OwnershipOp::TAKE)
        return reject("cannot repeat an ownership transfer; construct a fresh element instead");
    if (!check(value, element)) return IrType{};
    return result;
}

IrType TypeResolver::bufferPointerType(const Expr& target) {
    const ExprDeref* deref = as<ExprDeref>(target);
    if (!deref) return IrType{};
    IrType resolved = resolveExpr(deref->target);
    const IrTypePointer* pointer = irAs<IrTypePointer>(resolved);
    if (!pointer) return IrType{};
    return isIndexableType(pointer->inner) ? IrType{} : resolved;
}

bool TypeResolver::isIndexableType(const IrType& type) {
    switch (type.kind()) {
        case IrTypeKind::Array:
        case IrTypeKind::Map:
        case IrTypeKind::Set:
        case IrTypeKind::Pointer:
        case IrTypeKind::String: return true;
        case IrTypeKind::Named: return table.lookupMethod(irCast<IrTypeNamed>(type).name, "oper[]").has_value();
        default: return false;
    }
}

IrType TypeResolver::repeatedElementType(const Expr& construct) {
    std::optional<std::string> name;
    if (const ExprInferredMember* member = as<ExprInferredMember>(construct)) {
        name = table.lookupInferredMember(*member);
    } else if (const ExprCall* call = as<ExprCall>(construct)) {
        name = call->callee;
    }
    if (!name) return IrType{};
    return elementTypeNamed(*name);
}

IrType TypeResolver::elementTypeNamed(const std::string& name) {
    if (IrTypes::isPrimitiveName(name)) return IrTypes::fromName(name);
    if (table.lookupStruct(name)) return make(arena, IrTypeNamed{name});
    return IrTypes::any();
}

}  // namespace azora
