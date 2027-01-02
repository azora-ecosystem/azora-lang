// LlvmCodegen: statements, errors, reactive and lazy locals,
// loops, `when`, the string bridge bodies, `assert` and `trace`.
#include "backend/llvm_codegen.h"

#include <algorithm>

#include "backend/llvm_utf8_runtime.h"
#include "base/chars.h"
#include "base/collections.h"
#include "base/failure.h"
#include "base/text.h"

namespace azora {

namespace {

/** Whether the UTF-16 unit at byte [at] of UTF-8 [text] can continue a global's name; [length] gets the bytes it spans. */
bool continuesSymbolAt(const std::string& text, size_t at, size_t& length) {
    unsigned char b = (unsigned char)text[at];
    if (b < 0x80) {
        length = 1;
        char c = (char)b;
        return isLetterOrDigit((char16_t)b) || c == '.' || c == '_' || c == '$' || c == '-';
    }
    uint32_t cp = 0;
    size_t n = b >= 0xF0 ? 4 : b >= 0xE0 ? 3 : b >= 0xC0 ? 2 : 1;
    if (at + n > text.size()) n = 1;
    if (n == 1) {
        length = 1;
        return false;
    }
    cp = b & (n == 2 ? 0x1F : n == 3 ? 0x0F : 0x07);
    for (size_t i = 1; i < n; i++) cp = (cp << 6) | ((unsigned char)text[at + i] & 0x3F);
    length = n;
    // A supplementary character is a surrogate pair, and a surrogate is no letter.
    if (cp >= 0x10000) return false;
    return isLetterOrDigit((char16_t)cp);
}

bool symbolCharsAllContinue(const std::string& symbol) {
    for (char16_t c : decodeWtf8(symbol)) {
        if (!(isLetterOrDigit(c) || c == u'.' || c == u'_' || c == u'$' || c == u'-')) return false;
    }
    return true;
}

}  // namespace

/** Emits a list of statements, stopping as soon as a terminator is reached. */
void LlvmCodegen::emitStmts(const std::vector<IrStmt>& stmts) {
    for (const IrStmt& s : stmts) {
        emitStmt(s);
        if (terminated) break;
    }
}

void LlvmCodegen::emitStmt(const IrStmt& stmt) {
    switch (stmt.kind()) {
    case IrStmtKind::VarDecl: {
        const IrStmtVarDecl& s = cast<IrStmtVarDecl>(stmt);
        if (s.reactiveLifetime) {
            emitReactiveDecl(s.name, s.type, s.initializer);
        } else {
            emitLocalDecl(s.name, s.type, s.initializer, s.lazy);
        }
        break;
    }
    case IrStmtKind::FinDecl: {
        const IrStmtFinDecl& s = cast<IrStmtFinDecl>(stmt);
        if (s.reactiveLifetime) {
            emitReactiveDecl(s.name, s.type, s.initializer);
        } else {
            emitLocalDecl(s.name, s.type, s.initializer, s.lazy);
        }
        break;
    }
    case IrStmtKind::LetDecl: {
        const IrStmtLetDecl& s = cast<IrStmtLetDecl>(stmt);
        if (s.reactiveLifetime) {
            emitReactiveDecl(s.name, s.type, s.initializer);
        } else {
            emitLocalDecl(s.name, s.type, s.initializer, s.lazy);
        }
        break;
    }
    case IrStmtKind::Assignment: {
        const IrStmtAssignment& s = cast<IrStmtAssignment>(stmt);
        if (const LocalVar* entry = localVar(s.name)) {
            LocalVar local = *entry;
            // The value becomes the local's type as an initializer does: a pack stored in a spec's local is seen through a view.
            std::string value = local.declared ? emitInitializerForDeclaredType(local.declared, s.value) : emitExpr(s.value);
            emit("  store " + local.type + " " + value + ", " + local.type + "* " + local.address);
        } else {
            auto global = globalVars.find(s.name);
            if (global == globalVars.end()) fail("Assignment target '" + s.name + "' has no local or global storage");
            std::string type = global->second;
            std::string value = emitExpr(s.value);
            emit("  store " + type + " " + value + ", " + type + "* @" + s.name);
        }
        if (!emittingReactiveEffect) {
            OrderedSet<std::string> changed = invalidateLazyDependents(s.name);
            changed.add(s.name);
            std::vector<const IrStmtEffect*> fired;
            for (const IrStmtEffect* effect : activeReactiveEffects) {
                for (const std::string& dependency : effect->dependencies) {
                    if (changed.contains(dependency)) {
                        fired.push_back(effect);
                        break;
                    }
                }
            }
            for (const IrStmtEffect* effect : fired) emitReactiveEffect(*effect);
        }
        break;
    }
    case IrStmtKind::Return: {
        const IrStmtReturn& s = cast<IrStmtReturn>(stmt);
        if (s.value) {
            IrType declared = currentReturnType;
            std::string raw = emitExpr(s.value);
            emitFunctionExitCleanup();
            IrType valueType = typeOf(s.value);
            if (declared && irIs<IrTypeNothing>(declared)) {
                // A genuine Nothing expression has already terminated this block.
                emitTerminator("  unreachable");
            } else if (declared && !irIs<IrTypeUnit>(declared)) {
                std::string value = coerceNumeric(raw, valueType, declared);
                emitTerminator("  ret " + mapType(declared) + " " + value);
            } else if (irIs<IrTypeUnit>(valueType)) {
                // `void` carries no value: `ret void void` is rejected.
                emitTerminator("  ret void");
            } else {
                emitTerminator("  ret " + mapType(valueType) + " " + raw);
            }
        } else {
            // `main` is always lowered as `i32 @main`, so a bare `return` there yields exit code 0.
            emitFunctionExitCleanup();
            emitTerminator(currentIsMain ? "  ret i32 0" : "  ret void");
        }
        break;
    }
    case IrStmtKind::ExprStmt:
        if (const IrExprIndex* emptied = discardedElement(cast<IrStmtExprStmt>(stmt).expr)) emitDiscardedElement(*emptied);
        else if (!discardsPlacedField(cast<IrStmtExprStmt>(stmt).expr)) emitExpr(cast<IrStmtExprStmt>(stmt).expr);
        break;
    case IrStmtKind::Scope: emitScope(cast<IrStmtScope>(stmt)); break;
    case IrStmtKind::If: emitIf(cast<IrStmtIf>(stmt)); break;
    case IrStmtKind::Assert: emitAssert(cast<IrStmtAssert>(stmt)); break;
    case IrStmtKind::Trace: emitTrace(cast<IrStmtTrace>(stmt)); break;
    case IrStmtKind::While: emitWhile(cast<IrStmtWhile>(stmt)); break;
    case IrStmtKind::For: emitFor(cast<IrStmtFor>(stmt)); break;
    case IrStmtKind::Loop: emitLoop(cast<IrStmtLoop>(stmt)); break;
    case IrStmtKind::When: emitWhen(cast<IrStmtWhen>(stmt)); break;
    case IrStmtKind::Break: {
        const LoopTarget* target = findLoopTarget(cast<IrStmtBreak>(stmt).label);
        if (!target) fail("break outside of loop");
        emitTerminator("  br label %" + target->endLabel);
        break;
    }
    case IrStmtKind::Continue: {
        const LoopTarget* target = findLoopTarget(cast<IrStmtContinue>(stmt).label);
        if (!target) fail("continue outside of loop");
        emitTerminator("  br label %" + target->continueLabel);
        break;
    }
    case IrStmtKind::Exchange: emitExchange(cast<IrStmtExchange>(stmt)); break;
    case IrStmtKind::IndexAssign: emitIndexAssign(cast<IrStmtIndexAssign>(stmt)); break;
    case IrStmtKind::MemberAssign: emitMemberAssign(cast<IrStmtMemberAssign>(stmt)); break;
    case IrStmtKind::Defer: emitDeferRegistration(cast<IrStmtDefer>(stmt)); break;
    case IrStmtKind::Effect: {
        const IrStmtEffect& s = cast<IrStmtEffect>(stmt);
        activeReactiveEffects.push_back(&s);
        emitReactiveEffect(s);
        break;
    }
    case IrStmtKind::Yield: fail("LLVM cannot lower 'yield' yet; generators run on the interpreter");
    case IrStmtKind::ForEach: emitForEach(cast<IrStmtForEach>(stmt)); break;
    case IrStmtKind::Throw: emitThrow(cast<IrStmtThrow>(stmt)); break;
    case IrStmtKind::Try: emitTry(cast<IrStmtTry>(stmt)); break;
    case IrStmtKind::None: AZORA_UNREACHABLE();
    }
}

/** Finds the loop target for a `break`/`continue`: innermost when [label] is none, else the nearest loop tagged with it. */
const LlvmCodegen::LoopTarget* LlvmCodegen::findLoopTarget(const std::optional<std::string>& label) {
    if (!label) return loopStack.empty() ? nullptr : &loopStack.back();
    for (size_t i = loopStack.size(); i-- > 0;) {
        if (loopStack[i].label == label) return &loopStack[i];
    }
    return nullptr;
}

void LlvmCodegen::emitReactiveEffect(const IrStmtEffect& effect) {
    // A closure may write just one dependency. The other remembered
    // variables still live in the enclosing function's reactive storage.
    for (const std::string& name : effect.dependencies) {
        if (localVar(name)) continue;
        if (const ReactiveStorage* slot = reactiveStorage.get(slotKey(currentFunctionName, name))) {
            localVars[name] = LocalVar{"@" + slot->valueGlobal, mapType(slot->type)};
        }
    }
    bool previous = emittingReactiveEffect;
    emittingReactiveEffect = true;
    try {
        const IrExpr& condition = effect.condition;
        if (!condition) {
            emitStmts(effect.body);
            emittingReactiveEffect = previous;
            return;
        }
        // A conditional effect runs on the transition to true; the previous
        // answer lives in a module global.
        std::string edge = "@__azora_effect_edge_" + str(effect.id);
        std::string now = emitExpr(condition);
        std::string was = nextTmp();
        emit("  " + was + " = load i1, i1* " + edge);
        emit("  store i1 " + now + ", i1* " + edge);
        std::string notWas = nextTmp();
        emit("  " + notWas + " = xor i1 " + was + ", true");
        std::string rising = nextTmp();
        emit("  " + rising + " = and i1 " + now + ", " + notWas);

        std::string bodyLabel = nextLabel("effect_fire");
        std::string endLabel = nextLabel("effect_done");
        emitTerminator("  br i1 " + rising + ", label %" + bodyLabel + ", label %" + endLabel);
        startBlock(bodyLabel);
        emitStmts(effect.body);
        emitTerminator("  br label %" + endLabel);
        startBlock(endLabel);
    } catch (...) {
        emittingReactiveEffect = previous;
        throw;
    }
    emittingReactiveEffect = previous;
}

/** Raises an error: record it in the module's error slot, then leave the function by the normal path. */
void LlvmCodegen::emitThrow(const IrStmtThrow& stmt) {
    usesErrorSlot = true;
    std::string value = emitExpr(stmt.value);
    std::string slot = nextTmp();
    emit("  " + slot + " = bitcast " + mapType(typeOf(stmt.value)) + " " + value + " to i8*");
    emit("  store i8* " + slot + ", i8** @__azora_err");
    // A `throw` inside a `try` is caught here rather than unwinding.
    if (!errorHandlers.empty()) {
        emitTerminator("  br label %" + errorHandlers.back());
        return;
    }
    emitFunctionExitCleanup(true);
    emitReturnZero();
}

/** `a ?? b` - what `a` holds, or `b` when it holds nothing; both arms meet in a phi. */
std::string LlvmCodegen::emitNullCoalesce(const IrExprCall& expr) {
    const IrExpr& left = at(expr.args, 0);
    const IrExpr& right = at(expr.args, 1);
    std::string held = emitExpr(left);
    IrType leftType = typeOf(left);
    std::string slot = mapType(leftType);
    const IrTypeNullable* flagged = irAs<IrTypeNullable>(leftType);
    if (!flagged || !isFlagged(leftType)) {
        if (!endsWith(slot, "*")) return coerceNumeric(held, leftType, expr.type);
    }
    std::string isNull = nextTmp();
    if (flagged && isFlagged(leftType)) {
        std::string present = presentFlag(held, *flagged);
        emit("  " + isNull + " = xor i1 " + present + ", true");
    } else {
        emit("  " + isNull + " = icmp eq " + slot + " " + held + ", null");
    }
    std::string present = nextLabel("coalesce.value");
    std::string absent = nextLabel("coalesce.fallback");
    std::string done = nextLabel("coalesce.done");
    emitTerminator("  br i1 " + isNull + ", label %" + absent + ", label %" + present);

    startBlock(present);
    // An erased `T?` that holds something gives the slot it holds.
    bool slotted = flagged && isFlagged(leftType) && irIs<IrTypeAny>(nullableInner(*flagged)) && irIs<IrTypeAny>(expr.type);
    std::string value = slotted ? heldValue(held, *flagged) : coerceNumeric(held, leftType, expr.type);
    std::string valueBlock = currentBlock;
    emitTerminator("  br label %" + done);

    startBlock(absent);
    std::string fallback = coerceNumeric(emitExpr(right), typeOf(right), expr.type);
    std::string fallbackBlock = currentBlock;
    emitTerminator("  br label %" + done);

    startBlock(done);
    if (irIs<IrTypeUnit>(expr.type)) return "0";
    std::string result = nextTmp();
    emit("  " + result + " = phi " + mapType(expr.type) + " [ " + value + ", %" + valueBlock + " ], [ " + fallback + ", %" + fallbackBlock + " ]");
    return result;
}

/**
 * True when the IR text in [module] uses the global symbol `@[symbol]`. The
 * names after each `@` are read once, and on each later question only the
 * text appended since (from the start of the line it was appended to).
 */
bool LlvmCodegen::referencesSymbol(const std::string& module, const std::string& symbol) {
    if (symbol.empty() || !symbolCharsAllContinue(symbol)) return scansForSymbol(module, symbol);
    if (symbolUsesOf != &module) {
        symbolUsesOf = &module;
        symbolUses.clear();
        symbolUsesRead = 0;
    }
    size_t at = 0;
    if (symbolUsesRead > 0) {
        size_t found = module.rfind('\n', symbolUsesRead - 1);
        at = found == std::string::npos ? 0 : found;
    }
    while (at < module.size()) {
        if (module[at++] != '@') continue;
        size_t start = at;
        size_t length = 0;
        while (at < module.size() && continuesSymbolAt(module, at, length)) at += length;
        if (at > start) symbolUses.insert(module.substr(start, at - start));
    }
    symbolUsesRead = module.size();
    return symbolUses.count(symbol) != 0;
}

/** referencesSymbol by search, for a symbol spelled with characters the name index does not hold. */
bool LlvmCodegen::scansForSymbol(const std::string& module, const std::string& symbol) {
    std::string spelled = "@" + symbol;
    size_t at = module.find(spelled);
    while (at != std::string::npos) {
        size_t next = at + spelled.size();
        size_t length = 0;
        if (next >= module.size() || !continuesSymbolAt(module, next, length)) return true;
        at = module.find(spelled, at + 1);
    }
    return false;
}

/** Returns the current function's zero value, for a failure exit. */
void LlvmCodegen::emitReturnZero() {
    if (currentIsMain) {
        emitTerminator("  ret i32 0");
        return;
    }
    IrType declared = currentReturnType;
    if (!declared || irIs<IrTypeUnit>(declared)) {
        emitTerminator("  ret void");
        return;
    }
    if (irIs<IrTypeNothing>(declared)) {
        emitTerminator("  unreachable");
        return;
    }
    emitTerminator("  ret " + mapType(declared) + " " + defaultValue(declared));
}

/** `try { … } catch { … }`: the body runs with a handler pushed. */
void LlvmCodegen::emitTry(const IrStmtTry& stmt) {
    if (!stmt.catchBody) {
        emitStmts(stmt.body);
        return;
    }
    const std::vector<IrStmt>& catchBody = *stmt.catchBody;
    usesErrorSlot = true;
    std::string handler = nextLabel("catch");
    std::string done = nextLabel("try.done");
    std::string mark = beginTry();

    errorHandlers.push_back(handler);
    emitStmts(stmt.body);
    errorHandlers.pop_back();
    emitTerminator("  br label %" + done);

    startBlock(handler);
    if (stmt.catchName) {
        const std::string& name = *stmt.catchName;
        std::string type = mapType(IrTypes::any());
        const std::string* slot = allocaSlot(name, type);
        if (!slot) fail("the caught error '" + name + "' was not allocated");
        std::string address = *slot;
        std::string raised = nextTmp();
        emit("  " + raised + " = load i8*, i8** @__azora_err");
        emit("  store " + type + " " + raised + ", " + type + "* " + address);
        localVars[name] = LocalVar{address, type};
    }
    emit("  store i8* null, i8** @__azora_err");
    letGoOf(stmt.body, mark);
    emitStmts(catchBody);
    emitTerminator("  br label %" + done);

    startBlock(done);
}

/** Checks the error slot after a call that could have failed. */
void LlvmCodegen::emitErrorCheck() {
    usesErrorSlot = true;
    std::string raised = nextTmp();
    emit("  " + raised + " = load i8*, i8** @__azora_err");
    std::string failed = nextTmp();
    emit("  " + failed + " = icmp ne i8* " + raised + ", null");
    std::string onError = nextLabel("err");
    std::string onOk = nextLabel("ok");
    emitTerminator("  br i1 " + failed + ", label %" + onError + ", label %" + onOk);

    startBlock(onError);
    emitConstructionCleanup();
    emitFailure();

    startBlock(onOk);
}

/** Passes on the error raised: to the handler around this place, or out of the function. */
void LlvmCodegen::emitFailure() {
    if (!errorHandlers.empty()) {
        emitTerminator("  br label %" + errorHandlers.back());
    } else if (currentIsFailable) {
        // Leave the slot set: the caller's own check sees the same error.
        emitFunctionExitCleanup(true);
        emitReturnZero();
    } else {
        usesAbort = true;
        emit("  call void @__azora_abort()");
        emitTerminator("  unreachable");
    }
}

/** `expr catch fallback` - the expression's value, or the fallback if it failed. */
std::string LlvmCodegen::emitCatchExpr(const IrExprCatchExpr& expr) {
    usesErrorSlot = true;
    std::string handler = nextLabel("catch.expr");
    std::string done = nextLabel("catch.done");
    std::string type = mapType(expr.type);

    errorHandlers.push_back(handler);
    // A catch inside an argument resumes evaluation of the enclosing call.
    // Only the values created inside its primary are abandoned on failure.
    auto outerOwners = std::exchange(constructionOwners, {});
    auto outerPending = std::exchange(pendingTemporaries, {});
    std::string primary = emitExpr(expr.expr);
    constructionOwners = std::move(outerOwners);
    pendingTemporaries = std::move(outerPending);
    errorHandlers.pop_back();
    std::string primaryValue = expr.successOnly ? "1" : coerceNumeric(primary, typeOf(expr.expr), expr.type);
    std::string primaryBlock = currentBlock;
    emitTerminator("  br label %" + done);

    startBlock(handler);
    // Nothing names the error: it goes, with what it carries.
    if (std::any_of(variantShapes.begin(), variantShapes.end(), [](const auto& shape) { return shape.second->error; })) {
        std::string raised = nextTmp();
        emit("  " + raised + " = load i8*, i8** @__azora_err");
        usesAllocatorRuntime = true;
        emit("  call void @__azora_free(i8* " + raised + ")");
    }
    emit("  store i8* null, i8** @__azora_err");
    std::string fallback = emitExpr(expr.fallback);
    std::string fallbackValue = coerceNumeric(fallback, typeOf(expr.fallback), expr.type);
    std::string fallbackBlock = currentBlock;
    emitTerminator("  br label %" + done);

    startBlock(done);
    if (irIs<IrTypeUnit>(expr.type)) return "0";
    std::string result = nextTmp();
    emit("  " + result + " = phi " + type + " [ " + primaryValue + ", %" + primaryBlock + " ], [ " + fallbackValue + ", %" + fallbackBlock + " ]");
    return result;
}

void LlvmCodegen::emitScope(const IrStmtScope& stmt) {
    if (stmt.label) {
        hasTestChildren = true;
        usesPuts = true;
        std::string name = addTextConstant("failed child: " + *stmt.label);
        emit("  store i8* " + name + ", i8** @__azora_test_child");
    }
    emitStmts(stmt.body);
    if (stmt.label && !terminated) emit("  store i8* null, i8** @__azora_test_child");
}

void LlvmCodegen::emitLocalDecl(const std::string& name, const IrType& type, const IrExpr& initializer, bool lazy /*= false*/) {
    if (irIs<IrTypeNothing>(type)) {
        // There can be no slot: evaluating the initializer must terminate.
        emitExpr(initializer);
        return;
    }
    std::string t = mapType(type);
    // The slot was hoisted to the entry block (see emitEntryAllocas).
    std::string alloca;
    if (const std::string* slot = allocaSlot(name, t)) {
        alloca = *slot;
    } else {
        // Fallback for slots the collector didn't see (should not happen).
        std::string reg = "%loc" + str(allocaCounter++) + "." + sanitizeName(name);
        emit("  " + reg + " = alloca " + t);
        setAllocaSlot(name, t, reg);
        alloca = reg;
    }
    localVars[name] = LocalVar{alloca, t, type};
    if (lazy) {
        declareLazy(name, type, initializer);
    } else {
        std::string value = emitInitializerForDeclaredType(type, initializer);
        emit("  store " + t + " " + value + ", " + t + "* " + alloca);
    }
}

void LlvmCodegen::collectReactiveStorage(const std::string& owner, const std::vector<IrStmt>& stmts) {
    for (const IrStmt& stmt : stmts) {
        switch (stmt.kind()) {
        case IrStmtKind::VarDecl: {
            const IrStmtVarDecl& s = cast<IrStmtVarDecl>(stmt);
            if (s.reactiveLifetime) registerReactiveStorage(owner, s.name, s.type);
            break;
        }
        case IrStmtKind::FinDecl: {
            const IrStmtFinDecl& s = cast<IrStmtFinDecl>(stmt);
            if (s.reactiveLifetime) registerReactiveStorage(owner, s.name, s.type);
            break;
        }
        case IrStmtKind::LetDecl: {
            const IrStmtLetDecl& s = cast<IrStmtLetDecl>(stmt);
            if (s.reactiveLifetime) registerReactiveStorage(owner, s.name, s.type);
            break;
        }
        case IrStmtKind::If: {
            const IrStmtIf& s = cast<IrStmtIf>(stmt);
            collectReactiveStorage(owner, s.thenBranch);
            if (s.elseBranch) collectReactiveStorage(owner, *s.elseBranch);
            break;
        }
        case IrStmtKind::Scope: collectReactiveStorage(owner, cast<IrStmtScope>(stmt).body); break;
        case IrStmtKind::While: collectReactiveStorage(owner, cast<IrStmtWhile>(stmt).body); break;
        case IrStmtKind::For: collectReactiveStorage(owner, cast<IrStmtFor>(stmt).body); break;
        case IrStmtKind::ForEach: collectReactiveStorage(owner, cast<IrStmtForEach>(stmt).body); break;
        case IrStmtKind::Loop: collectReactiveStorage(owner, cast<IrStmtLoop>(stmt).body); break;
        case IrStmtKind::When: {
            const IrStmtWhen& s = cast<IrStmtWhen>(stmt);
            for (const IrWhenBranch& branch : s.branches) collectReactiveStorage(owner, branch.body);
            if (s.elseBranch) collectReactiveStorage(owner, *s.elseBranch);
            break;
        }
        case IrStmtKind::Try: {
            const IrStmtTry& s = cast<IrStmtTry>(stmt);
            collectReactiveStorage(owner, s.body);
            if (s.catchBody) collectReactiveStorage(owner, *s.catchBody);
            break;
        }
        case IrStmtKind::Defer: collectReactiveStorage(owner, cast<IrStmtDefer>(stmt).body); break;
        case IrStmtKind::Effect: {
            const IrStmtEffect& s = cast<IrStmtEffect>(stmt);
            // A conditional effect needs a global to remember its last answer,
            // discovered here because globals are written before any body.
            if (s.condition) reactiveEffectEdges.add("@__azora_effect_edge_" + str(s.id));
            collectReactiveStorage(owner, s.body);
            break;
        }
        default:
            break;
        }
        // A `remember` inside a block belongs to the owner that runs the block,
        // so the expressions are walked for the lambdas they carry.
        forEachStatementExpr(stmt, [&](const IrExpr& e) { collectReactiveStorageInExpr(owner, e); });
    }
}

/** Walks [expr] for lambda bodies, registering their reactive declarations. */
void LlvmCodegen::collectReactiveStorageInExpr(const std::string& owner, const IrExpr& expr) {
    switch (expr.kind()) {
    case IrExprKind::Lambda: collectReactiveStorage(owner, cast<IrExprLambda>(expr).body); break;
    case IrExprKind::Call: {
        const IrExprCall& e = cast<IrExprCall>(expr);
        for (const IrExpr& a : e.args) collectReactiveStorageInExpr(owner, a);
        if (e.receiver) collectReactiveStorageInExpr(owner, e.receiver);
        break;
    }
    case IrExprKind::MethodCall: {
        const IrExprMethodCall& e = cast<IrExprMethodCall>(expr);
        collectReactiveStorageInExpr(owner, e.target);
        for (const IrExpr& a : e.args) collectReactiveStorageInExpr(owner, a);
        break;
    }
    case IrExprKind::Binary: {
        const IrExprBinary& e = cast<IrExprBinary>(expr);
        collectReactiveStorageInExpr(owner, e.left);
        collectReactiveStorageInExpr(owner, e.right);
        break;
    }
    case IrExprKind::Unary: collectReactiveStorageInExpr(owner, cast<IrExprUnary>(expr).operand); break;
    case IrExprKind::IncDec: collectReactiveStorageInExpr(owner, IrExpr(cast<IrExprIncDec>(expr).target)); break;
    case IrExprKind::Member: collectReactiveStorageInExpr(owner, cast<IrExprMember>(expr).target); break;
    case IrExprKind::Index: {
        const IrExprIndex& e = cast<IrExprIndex>(expr);
        collectReactiveStorageInExpr(owner, e.target);
        collectReactiveStorageInExpr(owner, e.index);
        break;
    }
    case IrExprKind::ArrayLiteral:
        for (const IrExpr& e : cast<IrExprArrayLiteral>(expr).elements) collectReactiveStorageInExpr(owner, e);
        break;
    case IrExprKind::StructCtor:
        for (const IrExpr& a : cast<IrExprStructCtor>(expr).args) collectReactiveStorageInExpr(owner, a);
        break;
    case IrExprKind::IfExpr: {
        const IrExprIfExpr& e = cast<IrExprIfExpr>(expr);
        collectReactiveStorageInExpr(owner, e.condition);
        collectReactiveStorageInExpr(owner, e.thenExpr);
        collectReactiveStorageInExpr(owner, e.elseExpr);
        break;
    }
    default:
        break;
    }
}

/** Applies [visit] to each expression a statement holds directly. */
void LlvmCodegen::forEachStatementExpr(const IrStmt& stmt, const std::function<void(const IrExpr&)>& visit) {
    switch (stmt.kind()) {
    case IrStmtKind::VarDecl: visit(cast<IrStmtVarDecl>(stmt).initializer); break;
    case IrStmtKind::FinDecl: visit(cast<IrStmtFinDecl>(stmt).initializer); break;
    case IrStmtKind::LetDecl: visit(cast<IrStmtLetDecl>(stmt).initializer); break;
    case IrStmtKind::ExprStmt: visit(cast<IrStmtExprStmt>(stmt).expr); break;
    case IrStmtKind::Return: {
        const IrStmtReturn& s = cast<IrStmtReturn>(stmt);
        if (s.value) visit(s.value);
        break;
    }
    case IrStmtKind::Assignment: visit(cast<IrStmtAssignment>(stmt).value); break;
    default:
        break;
    }
}

void LlvmCodegen::registerReactiveStorage(const std::string& owner, const std::string& name, const IrType& type) {
    std::string base = "__azora_reactive_" + sanitizeName(owner) + "_" + sanitizeName(name);
    reactiveStorage.set(slotKey(owner, name), ReactiveStorage{base, base + "_initialized", type});
}

void LlvmCodegen::emitReactiveDecl(const std::string& name, const IrType& type, const IrExpr& initializer) {
    const ReactiveStorage* found = reactiveStorage.get(slotKey(currentFunctionName, name));
    if (!found) fail("missing reactive storage for '" + currentFunctionName + "::" + name + "'");
    ReactiveStorage storage = *found;
    std::string llvmType = mapType(type);
    localVars[name] = LocalVar{"@" + storage.valueGlobal, llvmType};
    std::string initialized = nextTmp();
    std::string initialize = nextLabel("reactive_init");
    std::string ready = nextLabel("reactive_ready");
    emit("  " + initialized + " = load i1, i1* @" + storage.initGlobal);
    emitTerminator("  br i1 " + initialized + ", label %" + ready + ", label %" + initialize);
    startBlock(initialize);
    std::string value = emitInitializerForDeclaredType(type, initializer);
    emit("  store " + llvmType + " " + value + ", " + llvmType + "* @" + storage.valueGlobal);
    emit("  store i1 1, i1* @" + storage.initGlobal);
    emitTerminator("  br label %" + ready);
    startBlock(ready);
}

std::string LlvmCodegen::emitInitializerForDeclaredType(const IrType& type, const IrExpr& initializer) {
    std::optional<std::string> stdlibCollection = emitStdlibCollectionInitializer(type, initializer);
    if (stdlibCollection) return *stdlibCollection;
    std::string raw = emitExpr(initializer);
    return coerceNumeric(raw, typeOf(initializer), type);
}

std::optional<std::string> LlvmCodegen::emitStdlibCollectionInitializer(const IrType& type, const IrExpr& initializer) {
    const IrTypeNamed* named = irAs<IrTypeNamed>(type);
    if (!named) return std::nullopt;
    if (!structDefs.contains(named->name)) return std::nullopt;
    const std::string& n = named->name;
    if ((n == "List" || n == "MutableList") && is<IrExprArrayLiteral>(initializer)) {
        const IrExprArrayLiteral& literal = cast<IrExprArrayLiteral>(initializer);
        const IrTypeArray* arrayType = irAs<IrTypeArray>(literal.type);
        IrType element = arrayType ? arrayType->element : IrTypes::any();
        std::string packed = emitArrayLiteral(literal, true);
        return emitStdlibSequenceFromPacked(n, packed, element);
    }
    if ((n == "Set" || n == "MutableSet") && is<IrExprSetLit>(initializer)) {
        const IrExprSetLit& literal = cast<IrExprSetLit>(initializer);
        const IrTypeSet* setType = irAs<IrTypeSet>(literal.type);
        IrType element = setType ? setType->element : IrTypes::any();
        std::string packed = emitSetLiteral(literal);
        return emitStdlibSequenceFromPacked(n, packed, element);
    }
    if ((n == "Map" || n == "MutableMap") && is<IrExprMapLit>(initializer)) {
        const IrExprMapLit& literal = cast<IrExprMapLit>(initializer);
        const IrTypeMap* found = irAs<IrTypeMap>(literal.type);
        IrTypeMap mapType = found ? *found : IrTypeMap{IrTypes::any(), IrTypes::any()};
        std::string packed = emitMapLiteral(literal);
        return emitStdlibMapFromPacked(n, packed, mapType);
    }
    return std::nullopt;
}

void LlvmCodegen::emitIf(const IrStmtIf& stmt) {
    std::string cond = emitExpr(stmt.condition);
    std::string thenLabel = nextLabel("then");
    std::string elseLabel = nextLabel("else");
    std::string mergeLabel = nextLabel("merge");

    if (stmt.elseBranch) {
        emitTerminator("  br i1 " + cond + ", label %" + thenLabel + ", label %" + elseLabel);
    } else {
        emitTerminator("  br i1 " + cond + ", label %" + thenLabel + ", label %" + mergeLabel);
    }

    startBlock(thenLabel);
    emitStmts(stmt.thenBranch);
    emitTerminator("  br label %" + mergeLabel);

    if (stmt.elseBranch) {
        startBlock(elseLabel);
        emitStmts(*stmt.elseBranch);
        emitTerminator("  br label %" + mergeLabel);
    }

    startBlock(mergeLabel);
}

void LlvmCodegen::emitWhile(const IrStmtWhile& stmt) {
    std::string condLabel = nextLabel("while_cond");
    std::string bodyLabel = nextLabel("while_body");
    std::string endLabel = nextLabel("while_end");

    std::string mark = beginTurns(stmt.body);
    std::string turnLabel = turnEnd(mark, condLabel);
    emitTerminator("  br label %" + condLabel);
    startBlock(condLabel);
    std::string cond = emitExpr(stmt.condition);
    emitTerminator("  br i1 " + cond + ", label %" + bodyLabel + ", label %" + endLabel);

    startBlock(bodyLabel);
    loopStack.push_back(LoopTarget{turnLabel, endLabel, stmt.label});
    emitStmts(stmt.body);
    loopStack.pop_back();
    emitTerminator("  br label %" + turnLabel);
    emitTurnEnd(stmt.body, mark, turnLabel, condLabel);

    startBlock(endLabel);
}

void LlvmCodegen::emitFor(const IrStmtFor& stmt) {
    // Semantic range bounds and steps are Int; progression is kept in i64.
    if (!(irEquals(typeOf(stmt.start), IrTypes::intType()) && irEquals(typeOf(stmt.end), IrTypes::intType()))) fail("Check failed.");
    std::string start = emitExpr(stmt.start);
    std::string end = emitExpr(stmt.end);
    std::string step = stmt.step ? emitExpr(stmt.step) : "1";
    std::string startWide = nextTmp();
    emit("  " + startWide + " = sext i32 " + start + " to i64");
    std::string endWide = nextTmp();
    emit("  " + endWide + " = sext i32 " + end + " to i64");
    std::string stepWide = nextTmp();
    emit("  " + stepWide + " = sext i32 " + step + " to i64");
    std::string validStep = nextTmp();
    emit("  " + validStep + " = icmp sgt i64 " + stepWide + ", 0");
    std::string validLabel = nextLabel("for_step_valid");
    std::string invalidLabel = nextLabel("for_step_invalid");
    emitTerminator("  br i1 " + validStep + ", label %" + validLabel + ", label %" + invalidLabel);
    startBlock(invalidLabel);
    usesAbort = true;
    emit("  call void @__azora_abort()");
    emitTerminator("  unreachable");
    startBlock(validLabel);

    std::string counterAlloca;
    if (const std::string* slot = allocaSlot(stmt.counter, "i32")) {
        counterAlloca = *slot;
    } else {
        std::string reg = "%loc" + str(allocaCounter++) + "." + sanitizeName(stmt.counter);
        emit("  " + reg + " = alloca i32");
        setAllocaSlot(stmt.counter, "i32", reg);
        counterAlloca = reg;
    }
    localVars[stmt.counter] = LocalVar{counterAlloca, "i32"};
    std::string initial = startWide;
    if (stmt.descending) {
        initial = nextTmp();
        emit("  " + initial + " = sub i64 " + startWide + ", 1");
    }
    std::optional<std::string> indexAlloca;
    if (stmt.indexName) {
        const std::string& name = *stmt.indexName;
        std::string slot;
        if (const std::string* found = allocaSlot(name, "i32")) {
            slot = *found;
        } else {
            std::string reg = "%loc" + str(allocaCounter++) + "." + sanitizeName(name);
            emit("  " + reg + " = alloca i32");
            setAllocaSlot(name, "i32", reg);
            slot = reg;
        }
        emit("  store i32 0, i32* " + slot);
        localVars[name] = LocalVar{slot, "i32"};
        indexAlloca = slot;
    }
    std::string condLabel = nextLabel("for_cond");
    std::string bodyLabel = nextLabel("for_body");
    std::string incLabel = nextLabel("for_inc");
    std::string endLabel = nextLabel("for_end");
    // A phi holds progression without allocating a new stack slot.
    std::string entryLabel = nextLabel("for_entry");
    std::string mark = beginTurns(stmt.body);
    std::string turnLabel = turnEnd(mark, incLabel);
    emitTerminator("  br label %" + entryLabel);
    startBlock(entryLabel);
    emitTerminator("  br label %" + condLabel);
    startBlock(condLabel);
    std::string current = nextTmp();
    std::string next = "%" + nextLabel("for_next");
    emit("  " + current + " = phi i64 [ " + initial + ", %" + entryLabel + " ], [ " + next + ", %" + incLabel + " ]");
    std::string pred = stmt.descending ? "sge" : stmt.inclusive ? "sle" : "slt";
    std::string cmp = nextTmp();
    emit("  " + cmp + " = icmp " + pred + " i64 " + current + ", " + endWide);
    emitTerminator("  br i1 " + cmp + ", label %" + bodyLabel + ", label %" + endLabel);

    startBlock(bodyLabel);
    std::string row = nextTmp();
    emit("  " + row + " = trunc i64 " + current + " to i32");
    emit("  store i32 " + row + ", i32* " + counterAlloca);
    loopStack.push_back(LoopTarget{turnLabel, endLabel, stmt.label});
    emitStmts(stmt.body);
    loopStack.pop_back();
    emitTerminator("  br label %" + turnLabel);
    emitTurnEnd(stmt.body, mark, turnLabel, incLabel);

    startBlock(incLabel);
    std::string op = stmt.descending ? "sub" : "add";
    emit("  " + next + " = " + op + " i64 " + current + ", " + stepWide);
    if (indexAlloca) {
        std::string ordinal = nextTmp();
        emit("  " + ordinal + " = load i32, i32* " + *indexAlloca);
        std::string nextOrdinal = nextTmp();
        emit("  " + nextOrdinal + " = add i32 " + ordinal + ", 1");
        emit("  store i32 " + nextOrdinal + ", i32* " + *indexAlloca);
    }
    emitTerminator("  br label %" + condLabel);
    startBlock(endLabel);
}

void LlvmCodegen::emitForEach(const IrStmtForEach& stmt) {
    IrType iterable = typeOf(stmt.iterable);
    IrType elemType;
    if (const IrTypeArray* a = irAs<IrTypeArray>(iterable)) {
        elemType = a->element;
    } else if (const IrTypeSet* s = irAs<IrTypeSet>(iterable)) {
        elemType = s->element;
    }
    if (!elemType) fail("LLVM cannot walk a " + shown(iterable) + " with 'for … in' yet");
    std::string et = mapType(elemType);

    std::string elemAlloca;
    if (const std::string* slot = allocaSlot(stmt.elem, et)) {
        elemAlloca = *slot;
    } else {
        std::string reg = "%loc" + str(allocaCounter++) + "." + sanitizeName(stmt.elem);
        emit("  " + reg + " = alloca " + et);
        setAllocaSlot(stmt.elem, et, reg);
        elemAlloca = reg;
    }
    std::string iterationName = foreachIndexName(stmt.elem);
    std::string iterationAlloca;
    if (const std::string* slot = allocaSlot(iterationName, "i64")) {
        iterationAlloca = *slot;
    } else {
        std::string reg = "%loc" + str(allocaCounter++) + "." + sanitizeName(iterationName);
        emit("  " + reg + " = alloca i64");
        setAllocaSlot(iterationName, "i64", reg);
        iterationAlloca = reg;
    }

    std::string raw = emitExpr(stmt.iterable);
    std::string len = emitArrayLengthI64(raw);
    std::string dataRaw = nextTmp();
    emit("  " + dataRaw + " = getelementptr i8, i8* " + raw + ", i64 8");
    std::string data = nextTmp();
    emit("  " + data + " = bitcast i8* " + dataRaw + " to " + et + "*");
    emit("  store i64 0, i64* " + iterationAlloca);
    ElementLayout layout = irIs<IrTypeArray>(iterable) ? elementLayout(raw, elemType) : ElementLayout{};
    std::optional<std::string> userIndexAlloca;
    if (stmt.indexName) {
        const std::string& name = *stmt.indexName;
        std::string indexType = mapType(IrTypes::intType());
        std::string slot;
        if (const std::string* found = allocaSlot(name, indexType)) {
            slot = *found;
        } else {
            std::string reg = "%loc" + str(allocaCounter++) + "." + sanitizeName(name);
            emit("  " + reg + " = alloca " + indexType);
            setAllocaSlot(name, indexType, reg);
            slot = reg;
        }
        emit("  store " + indexType + " 0, " + indexType + "* " + slot);
        localVars[name] = LocalVar{slot, indexType};
        userIndexAlloca = slot;
    }

    std::string condLabel = nextLabel("foreach_cond");
    std::string bodyLabel = nextLabel("foreach_body");
    std::string incLabel = nextLabel("foreach_inc");
    std::string endLabel = nextLabel("foreach_end");
    std::string mark = beginTurns(stmt.body);
    std::string turnLabel = turnEnd(mark, incLabel);

    emitTerminator("  br label %" + condLabel);
    startBlock(condLabel);
    std::string idx = nextTmp();
    emit("  " + idx + " = load i64, i64* " + iterationAlloca);
    std::string cmp = nextTmp();
    emit("  " + cmp + " = icmp ult i64 " + idx + ", " + len);
    emitTerminator("  br i1 " + cmp + ", label %" + bodyLabel + ", label %" + endLabel);

    startBlock(bodyLabel);
    std::string value;
    if (layout.asked()) {
        value = emitElement(raw, idx, elemType, layout);
    } else {
        std::string ep = nextTmp();
        emit("  " + ep + " = getelementptr " + et + ", " + et + "* " + data + ", i64 " + idx);
        value = nextTmp();
        emit("  " + value + " = load " + et + ", " + et + "* " + ep + ", align 1");
    }
    emit("  store " + et + " " + value + ", " + et + "* " + elemAlloca);
    if (userIndexAlloca) {
        std::string ordinal32 = nextTmp();
        emit("  " + ordinal32 + " = trunc i64 " + idx + " to i32");
        emit("  store i32 " + ordinal32 + ", i32* " + *userIndexAlloca);
    }
    localVars[stmt.elem] = LocalVar{elemAlloca, et};
    loopStack.push_back(LoopTarget{turnLabel, endLabel, stmt.label});
    emitStmts(stmt.body);
    loopStack.pop_back();
    emitTerminator("  br label %" + turnLabel);
    emitTurnEnd(stmt.body, mark, turnLabel, incLabel);

    startBlock(incLabel);
    std::string incLoaded = nextTmp();
    emit("  " + incLoaded + " = load i64, i64* " + iterationAlloca);
    std::string next = nextTmp();
    emit("  " + next + " = add i64 " + incLoaded + ", 1");
    emit("  store i64 " + next + ", i64* " + iterationAlloca);
    emitTerminator("  br label %" + condLabel);

    startBlock(endLabel);
}

void LlvmCodegen::emitLoop(const IrStmtLoop& stmt) {
    std::string bodyLabel = nextLabel("loop_body");
    std::string endLabel = nextLabel("loop_end");

    std::string mark = beginTurns(stmt.body);
    std::string turnLabel = turnEnd(mark, bodyLabel);
    emitTerminator("  br label %" + bodyLabel);
    startBlock(bodyLabel);
    loopStack.push_back(LoopTarget{turnLabel, endLabel, stmt.label});
    emitStmts(stmt.body);
    loopStack.pop_back();
    emitTerminator("  br label %" + turnLabel);
    emitTurnEnd(stmt.body, mark, turnLabel, bodyLabel);

    startBlock(endLabel);
}

/** Emits an equality test between a `when` scrutinee and the value of [pattern]. */
std::string LlvmCodegen::emitWhenEq(const IrType& scrutIrType, const std::string& scrutType, const std::string& scrut, const IrExpr& pattern) {
    IrType patternType = typeOf(pattern);
    if (isFlagged(scrutIrType) || isFlagged(patternType)) {
        // A nullable carrying a flag compares as `==` compares it. An `is`
        // pattern is a test, not a value to compare.
        const IrExprCall* call = as<IrExprCall>(pattern);
        if (call && call->name == "__isCheck") fail("LLVM cannot match " + shown(scrutIrType) + " against an `is` pattern yet");
        if (isNullLiteral(pattern)) return emitAbsent(scrut, irCast<IrTypeNullable>(scrutIrType));
        std::string value = emitExpr(pattern);
        EqualitySide left = equalitySide(scrut, scrutIrType);
        EqualitySide right = equalitySide(value, patternType);
        return emitSidesEqual(left, right);
    }
    if (isNullLiteral(pattern) && !mayBeNull(scrutIrType)) return "false";
    std::string pv = emitExpr(pattern);
    // Strings compare by content, not pointer identity; only `null` itself is an address.
    bool text = (irIs<IrTypeString>(scrutIrType) || isNullableText(scrutIrType)) && !isNullLiteral(pattern);
    // One built to be compared goes once it was.
    std::string built = text && TextCleanup::looseText(pattern) ? pv : "";
    if (text && (isNullableText(scrutIrType) || isNullableText(typeOf(pattern)))) {
        std::string same = emitNullableTextEq(scrut, pv);
        freeBuilt(built);
        return same;
    }
    std::string cmp = nextTmp();
    if (text) {
        usesStrcmp = true;
        emit("  " + cmp + " = call i32 @strcmp(i8* " + scrut + ", i8* " + pv + ")");
        freeBuilt(built);
        std::string eq = nextTmp();
        emit("  " + eq + " = icmp eq i32 " + cmp + ", 0");
        return eq;
    }
    if (IrTypes::isFloat(scrutIrType)) {
        // icmp is invalid on floating-point operands.
        return emitRealComparison(IrBinaryOp::EQ, scrutIrType, scrut, pv);
    } else {
        // Pointer scrutinees compare against `null`, not the integer `0`.
        std::string p = endsWith(scrutType, "*") && pv == "0" ? "null" : pv;
        emit("  " + cmp + " = icmp eq " + scrutType + " " + scrut + ", " + p);
    }
    return cmp;
}

/**
 * Native definitions for the referenced compiler string bridge intrinsics:
 * byte-level comparisons map to libc, and everything that counts, indexes or
 * decodes characters runs on the UTF-8 runtime.
 */
void LlvmCodegen::buildStringIntrinsics(std::string& sb) {
    auto def = [&](const std::string& name, const std::string& body) {
        const std::string* symbol = neededIntrinsics.get(name);
        if (!symbol) return;
        // The bodies are written against the bare name; the program calls the scope-mangled one.
        sb += replaceAll(trimIndent(body), "@" + name + "(", "@" + *symbol + "(");
        sb += "\n";
        sb += "\n";
    };
    if (neededIntrinsics.contains("startsWith") || neededIntrinsics.contains("endsWith")) {
        usesStrlen = true;
        usesStrncmp = true;
    }
    if (neededIntrinsics.contains("contains") || neededIntrinsics.contains("indexOf")) usesStrstr = true;
    if (neededIntrinsics.contains("substring")) usesMemcpy = true;
    // Every other string bridge counts or decodes code points.
    for (const auto& [name, _] : neededIntrinsics) {
        if (name != "startsWith" && name != "endsWith" && name != "contains") {
            usesUtf8 = true;
            break;
        }
    }

    for (const auto& [name, body] : LlvmUtf8Runtime::bridges()) def(name, body);
    def("startsWith", R"LL(
            define i1 @startsWith(i8* %s, i8* %p) {
              %lp = call i64 @strlen(i8* %p)
              %c = call i32 @strncmp(i8* %s, i8* %p, i64 %lp)
              %r = icmp eq i32 %c, 0
              ret i1 %r
            })LL");
    def("endsWith", R"LL(
            define i1 @endsWith(i8* %s, i8* %suf) {
            entry:
              %ls = call i64 @strlen(i8* %s)
              %lsuf = call i64 @strlen(i8* %suf)
              %short = icmp ult i64 %ls, %lsuf
              br i1 %short, label %no, label %check
            check:
              %off = sub i64 %ls, %lsuf
              %tail = getelementptr i8, i8* %s, i64 %off
              %c = call i32 @strncmp(i8* %tail, i8* %suf, i64 %lsuf)
              %r = icmp eq i32 %c, 0
              ret i1 %r
            no:
              ret i1 0
            })LL");
    // A byte search finds a code point boundary: UTF-8 never matches inside one.
    def("contains", R"LL(
            define i1 @contains(i8* %s, i8* %sub) {
              %p = call i8* @strstr(i8* %s, i8* %sub)
              %r = icmp ne i8* %p, null
              ret i1 %r
            })LL");
}

/** The first cell of a variant holds its case name as static text. */
std::string LlvmCodegen::emitSlotTag(const std::string& slot) {
    std::string tagpp = nextTmp();
    emit("  " + tagpp + " = bitcast i8* " + slot + " to i8**");
    std::string slottag = nextTmp();
    emit("  " + slottag + " = load i8*, i8** " + tagpp);
    return slottag;
}

std::string LlvmCodegen::emitSlotTagCheck(const std::string& scrut, const std::string& variantName) {
    usesStrcmp = true;
    std::string tagPtr = addTextConstant(variantName);
    std::string slottag = emitSlotTag(scrut);
    std::string c = nextTmp();
    emit("  " + c + " = call i32 @strcmp(i8* " + slottag + ", i8* " + tagPtr + ")");
    std::string eq = nextTmp();
    emit("  " + eq + " = icmp eq i32 " + c + ", 0");
    return eq;
}

/**
 * As above for an optional slot [scrut]: an absent one, which has no tag, is no variant. Neither is an [erased]
 * error of an enum without data: it is the name of its case, a constant, whose address is odd.
 */
std::string LlvmCodegen::emitHeldSlotTagCheck(const std::string& scrut, const std::string& variantName, bool erased) {
    std::string present;
    if (erased) {
        std::string address = nextTmp();
        emit("  " + address + " = ptrtoint i8* " + scrut + " to i64");
        std::string low = nextTmp();
        emit("  " + low + " = and i64 " + address + ", 1");
        present = nextTmp();
        emit("  " + present + " = icmp eq i64 " + low + ", 0");
    } else {
        present = nextTmp();
        emit("  " + present + " = icmp ne i8* " + scrut + ", null");
    }
    std::string heldLabel = nextLabel("when_held");
    std::string testedLabel = nextLabel("when_tested");
    std::string absentBlock = currentBlock;
    emitTerminator("  br i1 " + present + ", label %" + heldLabel + ", label %" + testedLabel);
    startBlock(heldLabel);
    std::string tagged = emitSlotTagCheck(scrut, variantName);
    std::string heldBlock = currentBlock;
    emitTerminator("  br label %" + testedLabel);
    startBlock(testedLabel);
    std::string eq = nextTmp();
    emit("  " + eq + " = phi i1 [ false, %" + absentBlock + " ], [ " + tagged + ", %" + heldBlock + " ]");
    return eq;
}

/**
 * The name of the case the caught [error] is, a constant. An error of an enum without data is that name itself, at an
 * odd address as every constant is; one with data is a slot, which starts with it.
 */
std::string LlvmCodegen::emitCaughtErrorName(const std::string& error) {
    bool slots = std::any_of(variantShapes.begin(), variantShapes.end(), [](const auto& shape) { return shape.second->error; });
    if (!slots) return error;
    std::string address = nextTmp();
    emit("  " + address + " = ptrtoint i8* " + error + " to i64");
    std::string low = nextTmp();
    emit("  " + low + " = and i64 " + address + ", 1");
    std::string named = nextTmp();
    emit("  " + named + " = icmp ne i64 " + low + ", 0");
    std::string slot = nextLabel("error.slot");
    std::string done = nextLabel("error.name");
    std::string before = currentBlock;
    emitTerminator("  br i1 " + named + ", label %" + done + ", label %" + slot);
    startBlock(slot);
    std::string tag = emitSlotTag(error);
    std::string slotBlock = currentBlock;
    emitTerminator("  br label %" + done);
    startBlock(done);
    std::string name = nextTmp();
    emit("  " + name + " = phi i8* [ " + error + ", %" + before + " ], [ " + tag + ", %" + slotBlock + " ]");
    return name;
}

/** Unboxes a matched slot's payloads into their pattern bindings' local slots. */
void LlvmCodegen::bindSlotPayloads(const std::string& scrut, const IrExprSlotPattern& pattern) {
    for (size_t i = 0; i < pattern.bindings.size(); i++) {
        const std::string& name = pattern.bindings[i];
        IrType type = i < pattern.bindingTypes.size() ? pattern.bindingTypes[i] : IrTypes::any();
        std::string t = mapType(type);
        std::string value = emitSlotPayload(scrut, (int32_t)i, type);
        std::string alloca;
        if (const std::string* slot = allocaSlot(name, t)) {
            alloca = *slot;
        } else {
            std::string reg = "%loc" + str(allocaCounter++) + "." + sanitizeName(name);
            emit("  " + reg + " = alloca " + t);
            setAllocaSlot(name, t, reg);
            alloca = reg;
        }
        emit("  store " + t + " " + value + ", " + t + "* " + alloca);
        localVars[name] = LocalVar{alloca, t};
    }
}

void LlvmCodegen::emitWhen(const IrStmtWhen& stmt) {
    IrType scrutIrType = typeOf(stmt.scrutinee);
    std::string scrutType = mapType(scrutIrType);
    std::string scrut = emitExpr(stmt.scrutinee);
    std::string endLabel = nextLabel("when_end");

    for (const IrWhenBranch& branch : stmt.branches) {
        std::string bodyLabel = nextLabel("when_body");
        // Test each pattern; any match jumps to the body, otherwise fall through.
        for (size_t i = 0; i < branch.patterns.size(); i++) {
            const IrExpr& pattern = branch.patterns[i];
            std::string cmp;
            const IrExprCall* test = as<IrExprCall>(pattern);
            if (const IrExprSlotPattern* sp = as<IrExprSlotPattern>(pattern)) {
                bool erased = irIs<IrTypeAny>(scrutIrType);
                cmp = erased || irIs<IrTypeNullable>(scrutIrType) ? emitHeldSlotTagCheck(scrut, sp->variantName, erased) : emitSlotTagCheck(scrut, sp->variantName);
            } else if (test && test->name == "__isCheck" && !isFlagged(scrutIrType)) {
                // An `is` pattern is a test of the scrutinee, not a value to compare it with.
                cmp = emitExpr(pattern);
            } else {
                cmp = emitWhenEq(scrutIrType, scrutType, scrut, pattern);
            }
            if (i + 1 == branch.patterns.size()) {
                std::string next = nextLabel("when_next");
                emitTerminator("  br i1 " + cmp + ", label %" + bodyLabel + ", label %" + next);
                startBlock(bodyLabel);
                // Bind slot payloads before the body runs.
                if (const IrExprSlotPattern* sp = as<IrExprSlotPattern>(pattern)) bindSlotPayloads(scrut, *sp);
                emitStmts(branch.body);
                emitTerminator("  br label %" + endLabel);
                startBlock(next);
            } else {
                std::string moreLabel = nextLabel("when_or");
                emitTerminator("  br i1 " + cmp + ", label %" + bodyLabel + ", label %" + moreLabel);
                startBlock(moreLabel);
            }
        }
    }

    if (stmt.elseBranch) emitStmts(*stmt.elseBranch);
    emitTerminator("  br label %" + endLabel);
    startBlock(endLabel);
}

void LlvmCodegen::emitAssert(const IrStmtAssert& stmt) {
    usesAbort = true;
    usesPuts = true;
    std::string cond = emitExpr(stmt.condition);
    std::string failLabel = nextLabel("assert_fail");
    std::string passLabel = nextLabel("assert_pass");
    emitTerminator("  br i1 " + cond + ", label %" + passLabel + ", label %" + failLabel);

    startBlock(failLabel);
    std::string msg = stringify(stmt.message);
    std::string unused = nextTmp();
    emit("  " + unused + " = call i32 @puts(i8* " + msg + ")");
    emit("  call void @__azora_abort()");
    emitTerminator("  unreachable");

    startBlock(passLabel);
}

void LlvmCodegen::emitTrace(const IrStmtTrace& stmt) {
    if (stmt.toStderr) usesDprintf = true;
    else usesPrintf = true;
    usesStrcmp = true;
    std::string rawLevel = emitExpr(stmt.level);
    std::string displayLevel = rawLevel;
    for (size_t i = stmt.variants.size(); i-- > 0;) {
        const std::string& variant = stmt.variants[i];
        std::string source = addTextConstant(variant);
        std::string display = addTextConstant(uppercase(variant));
        std::string comparison = nextTmp();
        emit("  " + comparison + " = call i32 @strcmp(i8* " + rawLevel + ", i8* " + source + ")");
        std::string matches = nextTmp();
        emit("  " + matches + " = icmp eq i32 " + comparison + ", 0");
        std::string selected = nextTmp();
        emit("  " + selected + " = select i1 " + matches + ", i8* " + display + ", i8* " + displayLevel);
        displayLevel = selected;
    }
    TextPiece msg = textOf(stmt.message);
    std::string fmtPtr = addTextConstant("[%s] %s\n");
    std::string unused = nextTmp();
    std::string sink = stmt.toStderr ? "(i32, i8*, ...) @dprintf(i32 2, i8* " : "(i8*, ...) @printf(i8* ";
    emit("  " + unused + " = call i32 " + sink + fmtPtr + ", i8* " + displayLevel + ", i8* " + msg.text + ")");
    freeBuilt(msg);
}

}  // namespace azora
