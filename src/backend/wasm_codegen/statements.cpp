// WasmCodegen: statements - declarations and assignments, returns, errors and
// `defer`, reactive and lazy locals, `if`/`when`/loops, `trace` and `<=>`.
#include "backend/wasm_codegen.h"

#include "base/chars.h"
#include "base/failure.h"
#include "base/text.h"
#include "ir/text_cleanup.h"

#include <algorithm>

namespace azora {

void WasmCodegen::emitStmt(const IrStmt& stmt) {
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
        std::optional<IrType> declared = variableType(s.name);
        IrType type = declared ? *declared : typeOf(s.value);
        std::string value = emitAs(s.value, type);
        line(storeVariable(s.name, type, value));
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
    case IrStmtKind::Exchange: emitExchange(cast<IrStmtExchange>(stmt)); break;
    case IrStmtKind::IndexAssign: {
        const IrStmtIndexAssign& s = cast<IrStmtIndexAssign>(stmt);
        IrType element = elementType(s.target);
        if (irIs<IrTypeArray>(typeOf(s.target)) && TextCleanup::isText(element)) {
            line(storeText(element, elemAddr(s.target, s.index), emitAs(s.value, element)));
            break;
        }
        const IrTypeNullable* optional = irAs<IrTypeNullable>(element);
        const IrType& held = optional ? optional->inner : element;
        if (irIs<IrTypeArray>(typeOf(s.target)) && isOwnedBlock(held)) {
            // What was there goes, unless it is put back in its own place.
            std::string at = newTemp("i32");
            std::string next = newTemp("i32");
            std::string before = newTemp("i32");
            line(cat({"(local.set ", at, " ", elemAddr(s.target, s.index), ") (local.set ", next, " ", emitAs(s.value, element), ") (local.set ", before,
                      " (i32.load (local.get ", at, "))) (i32.store (local.get ", at, ") (local.get ", next, ")) (if (i32.ne (local.get ", before,
                      ") (local.get ", next, ")) (then (call $", ownershipDropName(held), " (local.get ", before, "))))"}));
            break;
        }
        if (irIs<IrTypePointer>(typeOf(s.target)) && (irIs<IrTypeAny>(element) || isOwnedBlock(held))) {
            // A buffer that was told what it holds lets go of the element replaced.
            std::string buffer = newTemp("i32");
            std::string at = newTemp("i32");
            std::string next = newTemp(wasmType(element));
            auto address = [&](const std::string& value) { return wasmType(element) == "i64" ? "(i32.wrap_i64 " + value + ")" : value; };
            usesAlloc = true;
            line(cat({"(local.set ", buffer, " ", emitExpr(s.target), ") (local.set ", at, " (i32.add (local.get ", buffer, ") (i32.mul ", emitExpr(s.index),
                      " (i32.const ", str(wasmSize(element)), ")))) (local.set ", next, " ", emitAs(s.value, element), ") (call $__replaced (local.get ", buffer,
                      ") ", address(cat({"(", wasmLoad(element), " (local.get ", at, "))"})), " ", address("(local.get " + next + ")"), ") (",
                      wasmStore(element), " (local.get ", at, ") (local.get ", next, "))"}));
            break;
        }
        line(cat({"(", wasmStore(element), " ", elemAddr(s.target, s.index), " ", emitAs(s.value, element), ")"}));
        break;
    }
    case IrStmtKind::MemberAssign: {
        const IrStmtMemberAssign& s = cast<IrStmtMemberAssign>(stmt);
        FieldSlot field = fieldSlot(s.target, s.name);
        if (keepsText(s, field.type)) {
            line(storeText(field.type, fieldAddr(s.target, s.name), emitAs(s.value, field.type)));
            break;
        }
        const IrExprCall* call = as<IrExprCall>(s.value);
        if (irIs<IrTypePointer>(field.type) && call && (call->name == "__take" || call->name == "__alloc" || call->name == "__allocBuffer")) {
            // The new block holds what the one it replaces held.
            std::string at = newTemp("i32");
            line("(local.set " + at + " " + fieldAddr(s.target, s.name) + ")");
            usesAlloc = true;
            line(cat({"(i32.store (local.get ", at, ") (call $__holds_as ", emitAs(s.value, field.type), " (i32.load (local.get ", at, "))))"}));
            break;
        }
        line(cat({"(", wasmStore(field.type), " ", fieldAddr(s.target, s.name), " ", emitAs(s.value, field.type), ")"}));
        break;
    }
    case IrStmtKind::ExprStmt: {
        // Every expression lowering yields a private runtime value; Unit is
        // encoded as zero and Nothing as an unreachable block.
        std::string e = emitExpr(cast<IrStmtExprStmt>(stmt).expr);
        line("(drop " + e + ")");
        break;
    }
    case IrStmtKind::Return: {
        const IrExpr& value = cast<IrStmtReturn>(stmt).value;
        // The value is computed before the deferred bodies run, which is
        // what makes `return x` with a `defer` changing `x` return `x`.
        std::string deferred = exitCode(false);
        if (!value) {
            if (!deferred.empty()) line(deferred);
            line("(return)");
        } else if (irIs<IrTypeNothing>(typeOf(value))) {
            line("(drop " + emitExpr(value) + ")");
        } else if (irIs<IrTypeUnit>(currentReturnType)) {
            line("(drop " + emitExpr(value) + ")");
            if (!deferred.empty()) line(deferred);
            line("(return)");
        } else if (deferred.empty()) {
            line("(return " + emitAs(value, currentReturnType) + ")");
        } else {
            std::string result = newTemp(wasmType(currentReturnType));
            line(cat({"(local.set ", result, " ", emitAs(value, currentReturnType), ")"}));
            line(deferred);
            line("(return (local.get " + result + "))");
        }
        break;
    }
    case IrStmtKind::If: emitIf(cast<IrStmtIf>(stmt)); break;
    case IrStmtKind::When: emitWhen(cast<IrStmtWhen>(stmt)); break;
    case IrStmtKind::While: {
        const IrStmtWhile& s = cast<IrStmtWhile>(stmt);
        std::string condition = emitExpr(s.condition);
        emitWhile(s.label, condition, s.body, false, nullptr, nullptr);
        break;
    }
    case IrStmtKind::Loop: {
        const IrStmtLoop& s = cast<IrStmtLoop>(stmt);
        emitWhile(s.label, "(i32.const 1)", s.body, false, nullptr, nullptr);
        break;
    }
    case IrStmtKind::For: emitFor(cast<IrStmtFor>(stmt)); break;
    case IrStmtKind::ForEach: emitForEach(cast<IrStmtForEach>(stmt)); break;
    case IrStmtKind::Break: line("(br $" + breakTarget(cast<IrStmtBreak>(stmt).label) + ")"); break;
    case IrStmtKind::Continue: line("(br $" + continueTarget(cast<IrStmtContinue>(stmt).label) + ")"); break;
    case IrStmtKind::Scope:
        for (const IrStmt& s : cast<IrStmtScope>(stmt).body) emitStmt(s);
        break;
    case IrStmtKind::Assert: {
        const auto& assertion = cast<IrStmtAssert>(stmt);
        auto condition = emitExpr(assertion.condition);
        std::string report;
        if (reportAssertions) report = "(call $print_str " + stringify(assertion.message) + ") ";
        line("(if (i32.eqz " + condition + ") (then " + report + "unreachable))");
        break;
    }
    case IrStmtKind::Trace: emitTrace(cast<IrStmtTrace>(stmt)); break;
    case IrStmtKind::Throw: emitThrow(cast<IrStmtThrow>(stmt)); break;
    case IrStmtKind::Try: emitTry(cast<IrStmtTry>(stmt)); break;
    case IrStmtKind::Defer: {
        const IrStmtDefer* defer = &cast<IrStmtDefer>(stmt);
        const std::string* counter = nullptr;
        for (const auto& slot : deferSlots) {
            if (slot.first == defer) {
                counter = &slot.second;
                break;
            }
        }
        if (counter == nullptr) fail("WebAssembly cannot lower a 'defer' outside a function body yet");
        line("(local.set $" + *counter + " (i32.add (local.get $" + *counter + ") (i32.const 1)))");
        break;
    }
    case IrStmtKind::Effect: {
        const IrStmtEffect& effect = cast<IrStmtEffect>(stmt);
        activeReactiveEffects.push_back(&effect);
        emitReactiveEffect(effect);
        break;
    }
    case IrStmtKind::Yield: fail("WebAssembly cannot lower 'yield' yet; generators run on the interpreter");
    default: AZORA_UNREACHABLE();
    }
}

/** Whether the field [stmt] writes, a slot of [type], is a text's of which the pack is an owner. */
bool WasmCodegen::keepsText(const IrStmtMemberAssign& stmt, const IrType& type) {
    const IrTypeNullable* optional = irAs<IrTypeNullable>(type);
    bool erased = irIs<IrTypeAny>(optional ? optional->inner : type);
    if (!TextCleanup::isText(type) && !erased) return false;
    const IrTypeNamed* named = irAs<IrTypeNamed>(typeOf(stmt.target));
    auto definition = named ? structDefinitions.find(named->name) : structDefinitions.end();
    if (definition == structDefinitions.end() || definition->second->isUnion) return false;
    const std::vector<IrField>& fields = definition->second->fields;
    for (size_t i = 0; i < fields.size(); i++) {
        if (fields[i].name != stmt.name) continue;
        // A type parameter's field holds one where the pack's type, or the value, says so.
        return fields[i].ownsValue && (!erased || TextCleanup::holdsText(stmt.value) || TextCleanup::isText(heldFieldType(*definition->second, i, *named)));
    }
    return false;
}

/**
 * Raises an error: record it, then leave by failureExit.
 *
 * The function's own return value has no room for a failure, so the error
 * waits in the module's error slot for the check after the call.
 */
void WasmCodegen::emitThrow(const IrStmtThrow& stmt) {
    usesErrorSlot = true;
    std::string value = emitExpr(stmt.value);
    line("(global.set $__azora_err " + erase(value, typeOf(stmt.value)) + ")");
    line("(global.set $__azora_failed (i32.const 1))");
    line(failureExit());
}

/**
 * Where a failure goes from here: to the innermost handler, else out to the
 * caller with the function's zero value when the function can fail, else
 * nowhere - an error nothing can observe stops the program.
 */
std::string WasmCodegen::failureExit() {
    if (!errorHandlers.empty()) return "(br $" + errorHandlers.back() + ")";
    if (currentIsFailable && hasFunctionResult(currentReturnType)) {
        std::string deferred = exitCode(true);
        return trim(cat({deferred, " (return ", wasmZero(currentReturnType), ")"}));
    }
    if (currentIsFailable && irIs<IrTypeUnit>(currentReturnType)) return trim(exitCode(true) + " (return)");
    return "unreachable";
}

/**
 * Gives each `defer` in [body] a local counting how often it was reached.
 * Every exit runs each that many times, the last in source order first; see
 * the LLVM backend's twin for what that leaves out.
 */
void WasmCodegen::prepareDefers(const std::vector<IrStmt>& body) {
    deferSlots.clear();
    renderingDefers = false;
    std::vector<const IrStmtDefer*> found;
    collectDefers(body, found);
    for (const IrStmtDefer* stmt : found) {
        std::string counter = "__defer_" + str((long long)deferSlots.size());
        declareLocal(counter, IrTypes::intType());
        deferSlots.emplace_back(stmt, counter);
    }
}

// static
void WasmCodegen::collectDefers(const std::vector<IrStmt>& stmts, std::vector<const IrStmtDefer*>& into) {
    for (const IrStmt& stmt : stmts) {
        switch (stmt.kind()) {
        case IrStmtKind::Defer: into.push_back(&cast<IrStmtDefer>(stmt)); break;
        case IrStmtKind::If: {
            const IrStmtIf& s = cast<IrStmtIf>(stmt);
            collectDefers(s.thenBranch, into);
            if (s.elseBranch) collectDefers(*s.elseBranch, into);
            break;
        }
        case IrStmtKind::Scope: collectDefers(cast<IrStmtScope>(stmt).body, into); break;
        case IrStmtKind::While: collectDefers(cast<IrStmtWhile>(stmt).body, into); break;
        case IrStmtKind::For: collectDefers(cast<IrStmtFor>(stmt).body, into); break;
        case IrStmtKind::ForEach: collectDefers(cast<IrStmtForEach>(stmt).body, into); break;
        case IrStmtKind::Loop: collectDefers(cast<IrStmtLoop>(stmt).body, into); break;
        case IrStmtKind::When: {
            const IrStmtWhen& s = cast<IrStmtWhen>(stmt);
            for (const IrWhenBranch& branch : s.branches) collectDefers(branch.body, into);
            if (s.elseBranch) collectDefers(*s.elseBranch, into);
            break;
        }
        case IrStmtKind::Try: {
            const IrStmtTry& s = cast<IrStmtTry>(stmt);
            collectDefers(s.body, into);
            if (s.catchBody) collectDefers(*s.catchBody, into);
            break;
        }
        default: break;
        }
    }
}

/**
 * The deferred bodies an exit runs, as text: each `defer` drained by its
 * counter, last first. [failing] adds the `error defer`s, and a `rescue` that
 * runs clears the pending error, so the caller sees the zero value as a
 * success.
 */
std::string WasmCodegen::deferredCode(bool failing) {
    if (renderingDefers || deferSlots.empty()) return "";
    renderingDefers = true;
    std::string saved = out;
    int32_t savedIndent = indent;
    out.clear();
    for (size_t i = deferSlots.size(); i-- > 0;) {
        const IrStmtDefer& stmt = *deferSlots[i].first;
        std::string counter = deferSlots[i].second;
        if (stmt.onFail && !failing) continue;
        std::string n = str(blockCounter++);
        line("(block $defer_done_" + n + " (loop $defer_next_" + n);
        line("(br_if $defer_done_" + n + " (i32.eqz (local.get $" + counter + ")))");
        line("(local.set $" + counter + " (i32.sub (local.get $" + counter + ") (i32.const 1)))");
        for (const IrStmt& inner : stmt.body) emitStmt(inner);
        if (failing && stmt.suppress) {
            usesErrorSlot = true;
            line("(global.set $__azora_failed (i32.const 0))");
        }
        line("(br $defer_next_" + n + ")))");
    }
    std::string code = trim(out);
    out = saved;
    indent = savedIndent;
    renderingDefers = false;
    return code;
}

/**
 * `try { … } catch { e -> … }`.
 *
 * The body sits inside the handler's block, so a failure anywhere in it
 * branches out to the catch code that follows the block. That code binds the
 * error, then clears the flag: a handled error must not still be pending when
 * the next call checks.
 */
void WasmCodegen::emitTry(const IrStmtTry& stmt) {
    if (!stmt.catchBody) {
        for (const IrStmt& s : stmt.body) emitStmt(s);
        return;
    }
    usesErrorSlot = true;
    std::string n = str(blockCounter++);
    std::string done = "try_done_" + n;
    std::string handler = "catch_" + n;
    line("(block $" + done);
    indent++;
    line("(block $" + handler);
    indent++;
    errorHandlers.push_back(handler);
    for (const IrStmt& s : stmt.body) emitStmt(s);
    errorHandlers.pop_back();
    line("(br $" + done + ")");
    indent--;
    line(")");
    if (stmt.catchName) {
        declareLocal(*stmt.catchName, IrTypes::any());
        line(storeVariable(*stmt.catchName, IrTypes::any(), "(global.get $__azora_err)"));
    }
    line("(global.set $__azora_failed (i32.const 0))");
    for (const IrStmt& s : *stmt.catchBody) emitStmt(s);
    indent--;
    line(")");
}

/**
 * `expr catch fallback` - the expression's value, or the fallback if it failed.
 *
 * The primary runs inside the handler's block and leaves the whole expression
 * with its value; a failure in it falls out of that block onto the fallback
 * instead.
 */
std::string WasmCodegen::emitCatchExpr(const IrExprCatchExpr& expr) {
    usesErrorSlot = true;
    std::string n = str(blockCounter++);
    std::string done = "catch_done_" + n;
    std::string handler = "catch_expr_" + n;
    errorHandlers.push_back(handler);
    std::string primary = emitAs(expr.expr, expr.type);
    errorHandlers.pop_back();
    std::string fallback = emitAs(expr.fallback, expr.type);
    return cat({"(block $", done, " (result ", wasmType(expr.type), ") ", "(block $", handler, " (br $", done, " ", primary,
                ")) ", "(global.set $__azora_failed (i32.const 0)) ", fallback, ")"});
}

/**
 * [value], a call to a failable function, followed by the check that sends a
 * failure to failureExit before anything can use the value it returned in
 * place of one.
 */
std::string WasmCodegen::checkedCall(const std::string& value, const IrType& type) {
    usesErrorSlot = true;
    std::string scalar = wasmType(type);
    std::string result = newTemp(scalar);
    return cat({"(block (result ", scalar, ") (local.set ", result, " ", value, ") ", "(if (global.get $__azora_failed) (then ",
                failureExit(), ")) (local.get ", result, "))"});
}

void WasmCodegen::emitReactiveEffect(const IrStmtEffect& effect) {
    bool previous = emittingReactiveEffect;
    emittingReactiveEffect = true;
    for (const IrStmt& stmt : effect.body) emitStmt(stmt);
    emittingReactiveEffect = previous;
}

/** Select the same storage for assignment and value-producing mutation. */
std::string WasmCodegen::storeVariable(const std::string& name, const IrType& type, const std::string& value) {
    const ReactiveStorage* alias = reactiveAliases.get(name);
    std::string target = alias ? alias->valueGlobal : name;
    if (const std::string* boxed = boxedLocals.get(target)) {
        const IrType* declared = localIrTypes.get(target);
        return cat({"(", wasmStore(declared ? *declared : type), " (local.get $", *boxed, ") ", value, ")"});
    }
    const char* storage = alias != nullptr || (globalTypes.contains(target) && !localIrTypes.contains(target)) ? "global" : "local";
    return cat({"(", storage, ".set $", target, " ", value, ")"});
}

/** The declared type of the storage an assignment to [name] writes. */
std::optional<IrType> WasmCodegen::variableType(const std::string& name) {
    const ReactiveStorage* alias = reactiveAliases.get(name);
    std::string target = alias ? alias->valueGlobal : name;
    if (const IrType* local = localIrTypes.get(target)) return *local;
    if (const IrType* global = globalTypes.get(target)) return *global;
    return std::nullopt;
}

void WasmCodegen::emitLocalDecl(const std::string& name, const IrType& type, const IrExpr& initializer, bool lazy) {
    declareLocal(name, type);
    if (!lazy) {
        line(cat({"(local.set $", name, " ", emitAs(initializer, type), ")"}));
        return;
    }
    std::string flagName = "__lazy_init_" + name;
    declareLocal(flagName, IrTypes::boolean());
    line("(local.set $" + flagName + " (i32.const 0))");
    OrderedMap<std::string, IrType> refs;
    collectReferencedVars(initializer, refs);
    OrderedSet<std::string> dependencies;
    for (const auto& [ref, _] : refs) dependencies.add(ref);
    lazyLocals.set(name, LazyLocal{type, initializer, std::move(dependencies), flagName});
}

void WasmCodegen::collectReactiveStorage(const std::string& owner, const std::vector<IrStmt>& stmts) {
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
        case IrStmtKind::Effect: collectReactiveStorage(owner, cast<IrStmtEffect>(stmt).body); break;
        default: break;
        }
    }
}

// static
std::string WasmCodegen::reactiveKey(const std::string& owner, const std::string& name) {
    return owner + '\0' + name;
}

void WasmCodegen::registerReactiveStorage(const std::string& owner, const std::string& name, const IrType& type) {
    auto safe = [](const std::string& value) {
        std::u16string text = units(value);
        for (char16_t& c : text) {
            if (!(isLetterOrDigit(c) || c == u'_')) c = u'_';
        }
        return encodeUtf8(text);
    };
    std::string base = "__azora_reactive_" + safe(owner) + "_" + safe(name);
    reactiveStorage.set(reactiveKey(owner, name), ReactiveStorage{base, base + "_initialized", type});
}

void WasmCodegen::emitReactiveDecl(const std::string& name, const IrType& type, const IrExpr& initializer) {
    const ReactiveStorage* found = reactiveStorage.get(reactiveKey(currentFunctionName, name));
    if (found == nullptr) fail("missing reactive storage for '" + currentFunctionName + "::" + name + "'");
    ReactiveStorage storage = *found;
    reactiveAliases.set(name, storage);
    line("(if (i32.eqz (global.get $" + storage.initGlobal + "))");
    indent++;
    line("(then");
    indent++;
    line(cat({"(global.set $", storage.valueGlobal, " ", emitAs(initializer, type), ")"}));
    line("(global.set $" + storage.initGlobal + " (i32.const 1))");
    indent--;
    line("))");
    indent--;
}

void WasmCodegen::ensureLazyInitialized(const std::string& name) {
    const LazyLocal* found = lazyLocals.get(name);
    if (found == nullptr) return;
    LazyLocal lazy = *found;
    line("(if (i32.eqz (local.get $" + lazy.flagName + "))");
    indent++;
    line("(then");
    indent++;
    line(cat({"(local.set $", name, " ", emitAs(lazy.initializer, lazy.type), ")"}));
    line("(local.set $" + lazy.flagName + " (i32.const 1))");
    indent--;
    line("))");
    indent--;
}

OrderedSet<std::string> WasmCodegen::invalidateLazyDependents(const std::string& changed) {
    std::unordered_set<std::string> seen;
    return invalidateLazyDependents(changed, seen);
}

OrderedSet<std::string> WasmCodegen::invalidateLazyDependents(const std::string& changed,
                                                              std::unordered_set<std::string>& seen) {
    if (!seen.insert(changed).second) return {};
    OrderedSet<std::string> invalidated;
    for (size_t i = 0; i < lazyLocals.size(); i++) {
        std::string name = lazyLocals.entries[i].first;
        LazyLocal lazy = lazyLocals.entries[i].second;
        if (!lazy.dependencies.contains(changed)) continue;
        line("(local.set $" + lazy.flagName + " (i32.const 0))");
        invalidated.add(name);
        for (const std::string& further : invalidateLazyDependents(name, seen)) invalidated.add(further);
    }
    return invalidated;
}

void WasmCodegen::emitIf(const IrStmtIf& stmt) {
    line("(if " + emitExpr(stmt.condition));
    indent++;
    line("(then");
    indent++;
    for (const IrStmt& s : stmt.thenBranch) emitStmt(s);
    indent--;
    if (stmt.elseBranch) {
        line(")");
        line("(else");
        indent++;
        for (const IrStmt& s : *stmt.elseBranch) emitStmt(s);
        indent--;
        line("))");
    } else {
        line("))");
    }
    indent--;
}

void WasmCodegen::emitTrace(const IrStmtTrace& stmt) {
    if (!irIs<IrTypeString>(typeOf(stmt.message))) return;
    usesStrEq = true;
    std::string level = newTemp("i32");
    line(cat({"(local.set ", level, " ", emitExpr(stmt.level), ")"}));
    std::string displayLevel = "(local.get " + level + ")";
    for (size_t i = stmt.variants.size(); i-- > 0;) {
        const std::string& variant = stmt.variants[i];
        int32_t source = internString(variant);
        int32_t display = internString(uppercase(variant));
        displayLevel = cat({"(if (result i32) ", "(call $__str_eq (local.get ", level, ") (i32.const ", str(source), ")) ",
                            "(then (i32.const ", str(display), ")) (else ", displayLevel, "))"});
    }
    line("(call $write_str (i32.const " + str(internString("[")) + "))");
    line("(call $write_str " + displayLevel + ")");
    line("(call $write_str (i32.const " + str(internString("] ")) + "))");
    line(printText("print", textOf(stmt.message)));
}

/** Whether the `when` scrutinee, which [scrutinee] reads from its temporary, matches [pattern], as an i32; what was made for the test goes with it. */
std::string WasmCodegen::whenTest(const std::string& scrutinee, const IrType& scrutineeType, const IrExpr& pattern) {
    size_t mark = lentValues.size();
    std::string test = matches(scrutinee, scrutineeType, pattern);
    return freeLentValues(test, IrTypes::boolean(), mark);
}

std::string WasmCodegen::matches(const std::string& scrutinee, const IrType& scrutineeType, const IrExpr& pattern) {
    if (const IrExprSlotPattern* slot = as<IrExprSlotPattern>(pattern)) {
        usesIsCheck = true;
        return cat({"(call $__isCheck ", scrutinee, " (i32.const ", str(internString(slot->variantName)), "))"});
    }
    IrType patternType = typeOf(pattern);
    if (isFlagged(scrutineeType) || isFlagged(patternType)) {
        // A nullable carrying a flag compares as `==` compares it. An `is`
        // pattern is a test, not a value to compare.
        const IrExprCall* call = as<IrExprCall>(pattern);
        if (call != nullptr && call->name == "__isCheck") {
            fail("WebAssembly cannot match " + shown(scrutineeType) + " against an `is` pattern yet");
        }
        if (isNullLiteral(pattern)) return "(i32.eqz " + presenceOf(scrutinee) + ")";
        EqualitySide side = equalitySide(pattern);
        return "(block (result i32) " + side.set + " " + sidesEqual(equalitySide(scrutinee, scrutineeType), side) + ")";
    }
    // An `is` pattern is a test of the scrutinee, not a value to compare it with.
    if (const IrExprCall* call = as<IrExprCall>(pattern); call && call->name == "__isCheck") return emitExpr(pattern);
    if (isNullLiteral(pattern) && !mayBeNull(scrutineeType)) return "(i32.const 0)";
    if ((irIs<IrTypeString>(scrutineeType) || isNullableText(scrutineeType)) && !isNullLiteral(pattern)) {
        // Strings compare by content; only `null` itself is an address.
        bool nullable = isNullableText(scrutineeType) || isNullableText(patternType);
        std::string text = emitAs(pattern, scrutineeType);
        if (TextCleanup::looseText(pattern)) {
            std::string built = newTemp("i32");
            text = "(local.tee " + built + " " + text + ")";
            lentValues.push_back(freeText("(local.get " + built + ")"));
        }
        return textEq(scrutinee, text, nullable);
    }
    return cat({"(", numPrefix(scrutineeType), ".eq ", scrutinee, " ", emitAs(pattern, scrutineeType), ")"});
}

/** True when testing [pattern] does nothing a program could notice, so it may run after another has matched. */
// static
bool WasmCodegen::isConstantPattern(const IrExpr& pattern) {
    switch (pattern.kind()) {
    case IrExprKind::IntLiteral:
    case IrExprKind::DoubleLiteral:
    case IrExprKind::BoolLiteral:
    case IrExprKind::CharLiteral:
    case IrExprKind::StringLiteral:
    case IrExprKind::EnumLiteral:
    case IrExprKind::SlotPattern: return true;
    case IrExprKind::Var: return isNullLiteral(pattern);
    case IrExprKind::Unary: return isConstantPattern(cast<IrExprUnary>(pattern).operand);
    case IrExprKind::NumCast: return isConstantPattern(cast<IrExprNumCast>(pattern).value);
    default: return false;
    }
}

/**
 * Whether the scrutinee matches one of a branch's [patterns], as an i32. They
 * are tested in order and the first match ends it: a pattern that is not a
 * constant runs, with the statements its expression needs, only when none
 * before it matched.
 */
std::string WasmCodegen::emitBranchTest(const std::string& scrutinee, const IrType& scrutineeType, const std::vector<IrExpr>& patterns) {
    if (patterns.empty()) failWith(FailureKind::UnsupportedOperation, "Empty collection can't be reduced.");
    std::string matched = whenTest(scrutinee, scrutineeType, patterns[0]);
    std::string hit;
    for (size_t i = 1; i < patterns.size(); i++) {
        if (isConstantPattern(patterns[i])) {
            matched = "(i32.or " + matched + " " + whenTest(scrutinee, scrutineeType, patterns[i]) + ")";
            continue;
        }
        if (hit.empty()) hit = newTemp("i32");
        std::string known = "(local.get " + hit + ")";
        if (matched != known) line("(local.set " + hit + " " + matched + ")");
        line("(if (i32.eqz " + known + ")");
        indent++;
        line("(then");
        indent++;
        std::string test = whenTest(scrutinee, scrutineeType, patterns[i]);
        line("(local.set " + hit + " " + test + ")");
        indent--;
        line("))");
        indent--;
        matched = known;
    }
    return matched;
}

void WasmCodegen::emitWhen(const IrStmtWhen& stmt) {
    IrType scrutineeType = typeOf(stmt.scrutinee);
    std::string tmp = newTemp(wasmType(scrutineeType));
    line(cat({"(local.set ", tmp, " ", emitExpr(stmt.scrutinee), ")"}));
    int32_t depth = 0;
    for (const IrWhenBranch& b : stmt.branches) {
        line("(if " + emitBranchTest("(local.get " + tmp + ")", scrutineeType, b.patterns));
        indent++;
        line("(then");
        indent++;
        // Bind slot payloads: cell (index+1) of the tagged block.
        const IrExprSlotPattern* sp = nullptr;
        for (const IrExpr& p : b.patterns) {
            if (const IrExprSlotPattern* slot = as<IrExprSlotPattern>(p)) {
                sp = slot;
                break;
            }
        }
        if (sp != nullptr) {
            for (size_t bi = 0; bi < sp->bindings.size(); bi++) {
                const std::string& name = sp->bindings[bi];
                IrType type = bi < sp->bindingTypes.size() ? sp->bindingTypes[bi] : IrTypes::any();
                declareLocal(name, type);
                std::string cell = cat({"(i32.load (i32.add (local.get ", tmp, ") (i32.const ", str((long long)((bi + 1) * 4)), ")))"});
                line(cat({"(local.set $", name, " ", coerceWasm(cell, IrTypes::intType(), type), ")"}));
            }
        }
        for (const IrStmt& s : b.body) emitStmt(s);
        indent--;
        line(")");
        line("(else");
        indent++;
        depth++;
    }
    if (stmt.elseBranch) {
        for (const IrStmt& s : *stmt.elseBranch) emitStmt(s);
    }
    for (int32_t i = 0; i < depth; i++) {
        indent--;
        line("))");
        indent--;
    }
}

void WasmCodegen::emitWhile(const std::optional<std::string>& label, const std::string& cond, const std::vector<IrStmt>& body,
                            bool isFor, const std::function<void()>& bindIteration, const std::function<void()>& forInc) {
    std::string n = str(blockCounter++);
    std::string brk = "brk_" + n;
    std::string loop = "loop_" + n;
    std::string cont = isFor ? "cont_" + n : loop;
    std::optional<std::pair<std::string, std::string>> previousLabelTarget;
    if (label) {
        auto found = labelTargets.find(*label);
        if (found != labelTargets.end()) previousLabelTarget = found->second;
        labelTargets[*label] = {brk, cont};
    }
    loopStack.emplace_back(brk, cont);
    line("(block $" + brk);
    indent++;
    line("(loop $" + loop);
    indent++;
    line("(br_if $" + brk + " (i32.eqz " + cond + "))");
    if (isFor) {
        line("(block $" + cont);
        indent++;
    }
    if (bindIteration) bindIteration();
    for (const IrStmt& s : body) emitStmt(s);
    if (isFor) {
        indent--;
        line(")");
    }
    if (forInc) forInc();
    line("(br $" + loop + ")");
    indent--;
    line(")");
    indent--;
    line(")");
    loopStack.pop_back();
    if (label) {
        if (!previousLabelTarget) {
            labelTargets.erase(*label);
        } else {
            labelTargets[*label] = *previousLabelTarget;
        }
    }
}

void WasmCodegen::emitForEach(const IrStmtForEach& stmt) {
    IrType iterableType = typeOf(stmt.iterable);
    const IrTypeArray* array = irAs<IrTypeArray>(iterableType);
    if (array == nullptr) {
        fail("WebAssembly for-in requires an array; iteration over " + toString(iterableType) + " is not supported");
    }
    std::string raw = newTemp("i32");
    std::string length = newTemp("i32");
    std::string index = newTemp("i32");
    declareLocal(stmt.elem, array->element);
    if (stmt.indexName) declareLocal(*stmt.indexName, IrTypes::intType());
    line(cat({"(local.set ", raw, " ", emitExpr(stmt.iterable), ")"}));
    line("(local.set " + length + " (i32.load (local.get " + raw + ")))");
    line("(local.set " + index + " (i32.const 0))");
    std::string condition = "(i32.lt_u (local.get " + index + ") (local.get " + length + "))";
    emitWhile(
        stmt.label, condition, stmt.body, true,
        [&] {
            std::string address = cat({"(i32.add (local.get ", raw, ") (i32.add (i32.const 4) ", "(i32.mul (local.get ", index,
                                       ") (i32.const ", str(wasmSize(array->element)), "))))"});
            line(storeVariable(stmt.elem, array->element, cat({"(", wasmLoad(array->element), " ", address, ")"})));
            if (stmt.indexName) line(storeVariable(*stmt.indexName, IrTypes::intType(), "(local.get " + index + ")"));
        },
        [&] { line("(local.set " + index + " (i32.add (local.get " + index + ") (i32.const 1)))"); });
}

void WasmCodegen::emitFor(const IrStmtFor& stmt) {
    if (!irEquals(typeOf(stmt.start), IrTypes::intType()) || !irEquals(typeOf(stmt.end), IrTypes::intType())) {
        fail("Check failed.");
    }
    std::string n = str(blockCounter++);
    std::string cursor = "__range_cursor_" + n;
    std::string bound = "__range_bound_" + n;
    std::string step = "__range_step_" + n;
    declareLocal(stmt.counter, IrTypes::intType());
    declareLocal(cursor, IrTypes::longType());
    declareLocal(bound, IrTypes::longType());
    declareLocal(step, IrTypes::longType());
    line(cat({"(local.set $", cursor, " (i64.extend_i32_s ", emitExpr(stmt.start), "))"}));
    line(cat({"(local.set $", bound, " (i64.extend_i32_s ", emitExpr(stmt.end), "))"}));
    std::string stepExpr = stmt.step ? emitExpr(stmt.step) : "(i32.const 1)";
    line("(local.set $" + step + " (i64.extend_i32_s " + stepExpr + "))");
    line("(if (i64.le_s (local.get $" + step + ") (i64.const 0)) (then unreachable))");
    if (stmt.descending) line("(local.set $" + cursor + " (i64.sub (local.get $" + cursor + ") (i64.const 1)))");
    if (stmt.indexName) {
        declareLocal(*stmt.indexName, IrTypes::intType());
        line("(local.set $" + *stmt.indexName + " (i32.const 0))");
    }
    std::string cmp = stmt.descending ? "i64.ge_s" : stmt.inclusive ? "i64.le_s" : "i64.lt_s";
    // Set the visible row as the condition is entered. Progression remains
    // wide even when the last step leaves the Int range.
    std::string cond = "(block (result i32) (local.set $" + stmt.counter + " (i32.wrap_i64 (local.get $" + cursor + "))) " +
                       "(" + cmp + " (local.get $" + cursor + ") (local.get $" + bound + ")))";
    std::string op = stmt.descending ? "i64.sub" : "i64.add";
    emitWhile(stmt.label, cond, stmt.body, true, nullptr, [&] {
        line("(local.set $" + cursor + " (" + op + " (local.get $" + cursor + ") (local.get $" + step + ")))");
        if (stmt.indexName) {
            line("(local.set $" + *stmt.indexName + " (i32.add (local.get $" + *stmt.indexName + ") (i32.const 1)))");
        }
    });
}

WasmCodegen::ExchangeLocation WasmCodegen::exchangeLocation(const IrExpr& place) {
    switch (place.kind()) {
    case IrExprKind::Var: {
        const IrExprVar& v = cast<IrExprVar>(place);
        if (lazyLocals.contains(v.name) || reactiveAliases.contains(v.name)) {
            fail("exchange of reactive/lazy storage is not supported");
        }
        std::string name = v.name;
        IrType type = v.type;
        return ExchangeLocation{v.type, emitExpr(place),
                                [this, name, type](const std::string& value) { return storeVariable(name, type, value); }};
    }
    case IrExprKind::Member:
    case IrExprKind::Index: {
        // The stored type, which is erased for a generic field or element.
        const IrExprMember* member = as<IrExprMember>(place);
        IrType stored = member ? fieldSlot(member->target, member->name).type : elementType(cast<IrExprIndex>(place).target);
        std::string address = newTemp("i32");
        if (member) {
            line(cat({"(local.set ", address, " ", fieldAddr(member->target, member->name), ")"}));
        } else {
            const IrExprIndex& index = cast<IrExprIndex>(place);
            if (!irIs<IrTypeArray>(typeOf(index.target))) fail("exchange requires built-in array storage");
            std::string base = newTemp("i32");
            std::string at = newTemp("i32");
            line(cat({"(local.set ", base, " ", emitExpr(index.target), ")"}));
            if (!irEquals(typeOf(index.index), IrTypes::intType())) fail("WASM exchange index must be Int");
            line(cat({"(local.set ", at, " ", emitExpr(index.index), ")"}));
            line("(if (i32.ge_u (local.get " + at + ") (i32.load (local.get " + base + "))) (then unreachable))");
            line(cat({"(local.set ", address, " (i32.add (i32.add (local.get ", base, ") (i32.const 4)) (i32.mul (local.get ", at,
                      ") (i32.const ", str(wasmSize(stored)), "))))"}));
        }
        std::string read = cat({"(", wasmLoad(stored), " (local.get ", address, "))"});
        std::string store = wasmStore(stored);
        return ExchangeLocation{stored, read, [store, address](const std::string& value) {
                                    return "(" + store + " (local.get " + address + ") " + value + ")";
                                }};
    }
    default: fail("unsupported exchange location");
    }
}

void WasmCodegen::emitExchange(const IrStmtExchange& stmt) {
    ExchangeLocation left = exchangeLocation(stmt.left);
    ExchangeLocation right = exchangeLocation(stmt.right);
    std::string a = newTemp(wasmType(left.type));
    std::string b = newTemp(wasmType(right.type));
    line("(local.set " + a + " " + left.read + ")");
    line("(local.set " + b + " " + right.read + ")");
    line(left.write(coerceWasm("(local.get " + b + ")", right.type, left.type)));
    line(right.write(coerceWasm("(local.get " + a + ")", left.type, right.type)));
}

}  // namespace azora
