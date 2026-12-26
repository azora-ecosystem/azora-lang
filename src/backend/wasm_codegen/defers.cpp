// WasmCodegen: `defer`. Every way out of a function runs what was reached, the last first. A counter for each `defer` is enough
// where none stands in a loop; where one does, the function keeps a list (see ir/deferred.h): a block for each `defer` reached,
// and one with what the kept variables held as each turn ended. A block is the address of the one before it, a code, then values.
#include "backend/wasm_codegen.h"

#include "base/failure.h"
#include "base/text.h"

using namespace azora;

/** The code of the `defer` at [index] in the list: odd for one the end of its block makes needless. */
static std::string deferCode(const Deferred::Plan& plan, size_t index) { return str(2 * (long long)index + (plan.all[index]->ended ? 1 : 0)); }

/** The code of a turn of the loop at [index] in the list. */
static std::string turnCode(const Deferred::Plan& plan, size_t index) { return str(2 * (long long)(plan.all.size() + index)); }

/** Gives each `defer` in [body] a local counting how often it was reached, or the function its list. */
void WasmCodegen::prepareDefers(const std::vector<IrStmt>& body) {
    deferPlan = Deferred::planOf(body);
    renderingDefers = false;
    if (deferPlan.listed) {
        usesAlloc = usesDeferList = true;
        declareLocal("__deferred", IrTypes::intType());
        return;
    }
    for (size_t i = 0; i < deferPlan.all.size(); i++) declareLocal("__defer_" + str((long long)i), IrTypes::intType());
}

/** Reaching a `defer` registers it once more. */
void WasmCodegen::emitDeferRegistration(const IrStmtDefer& stmt) {
    int32_t index = deferPlan.indexOf(stmt);
    if (index < 0) fail("WebAssembly cannot lower a 'defer' outside a function body yet");
    if (deferPlan.listed) {
        line("(local.set $__deferred (call $__defer (local.get $__deferred) (i32.const " + deferCode(deferPlan, (size_t)index) + ") (i32.const 8)))");
        return;
    }
    std::string counter = "$__defer_" + str(index);
    line("(local.set " + counter + " (i32.add (local.get " + counter + ") (i32.const 1)))");
}

/** The body of the `defer` at [index]. A `rescue` clears the pending error, so the caller sees the zero value as a success. */
void WasmCodegen::emitDeferredBody(size_t index, bool failing) {
    const IrStmtDefer& stmt = *deferPlan.all[index];
    for (const IrStmt& inner : stmt.body) emitStmt(inner);
    if (!failing || !stmt.suppress) return;
    usesErrorSlot = true;
    line("(global.set $__azora_failed (i32.const 0))");
}

/** The deferred bodies an exit runs, as text. [failing] adds the `error defer`s. */
std::string WasmCodegen::deferredCode(bool failing) {
    if (renderingDefers || deferPlan.all.empty()) return "";
    renderingDefers = true;
    std::string saved = out;
    int32_t savedIndent = indent;
    out.clear();
    if (deferPlan.listed) emitListedDefers(failing);
    else emitCountedDefers(failing);
    std::string code = trim(out);
    out = saved;
    indent = savedIndent;
    renderingDefers = false;
    return code;
}

/** Each `defer` as often as it was reached, the last in source order first. */
void WasmCodegen::emitCountedDefers(bool failing) {
    for (size_t i = deferPlan.all.size(); i-- > 0;) {
        if (deferPlan.all[i]->onFail && !failing) continue;
        std::string counter = "$__defer_" + str((long long)i);
        std::string n = str(blockCounter++);
        line("(block $defer_done_" + n + " (loop $defer_next_" + n);
        line("(br_if $defer_done_" + n + " (i32.eqz (local.get " + counter + ")))");
        line("(local.set " + counter + " (i32.sub (local.get " + counter + ") (i32.const 1)))");
        emitDeferredBody(i, failing);
        line("(br $defer_next_" + n + ")))");
    }
}

/** The locals with what [loop] keeps, each with its type: a variable in memory of its own is known by its address. */
std::vector<std::pair<std::string, IrType>> WasmCodegen::keptLocals(const Deferred::Loop& loop) {
    std::vector<std::pair<std::string, IrType>> kept;
    auto add = [&](const std::string& name, const IrType& type) {
        declareLocal(name, type);
        if (!borrowedLocals.contains(name)) return kept.emplace_back("$" + name, type), void();
        if (!boxedLocals.contains(name)) boxedLocals.set(name, removePrefix(newTemp("i32"), "$"));
        kept.emplace_back("$" + *boxedLocals.get(name), IrTypes::intType());
    };
    for (const Deferred::Kept& variable : loop.kept) {
        if (irIs<IrTypeNothing>(variable.type)) continue;
        add(variable.name, variable.type);
        if (!variable.lazy) continue;
        std::string flag = "__lazy_init_" + variable.name;
        if (borrowedLocals.contains(variable.name)) borrowedLocals.add(flag);
        add(flag, IrTypes::boolean());
    }
    return kept;
}

/** What the list holds, the last first; a turn's block puts back what the variables held as it ended. */
void WasmCodegen::emitListedDefers(bool failing) {
    std::string n = str(blockCounter++);
    std::string node = newTemp("i32");
    std::string code = newTemp("i32");
    std::string next = "(br $defer_next_" + n + ")";
    line("(block $defer_done_" + n + " (loop $defer_next_" + n);
    line("(br_if $defer_done_" + n + " (i32.eqz (local.tee " + node + " (local.get $__deferred))))");
    line("(local.set $__deferred (i32.load (local.get " + node + ")))");
    line("(local.set " + code + " (i32.load offset=4 (local.get " + node + ")))");
    for (size_t i = 0; i < deferPlan.loops.size(); i++) {
        if (!deferPlan.loops[i].looksBack) continue;
        line("(if (i32.eq (local.get " + code + ") (i32.const " + turnCode(deferPlan, i) + ")) (then");
        int32_t offset = 8;
        for (const auto& [local, type] : keptLocals(deferPlan.loops[i])) {
            offset = alignTo(offset, wasmAlignment(type));
            line("(local.set " + local + " (" + wasmLoad(type) + " offset=" + str(offset) + " (local.get " + node + ")))");
            offset += wasmSize(type);
        }
        line("))");
    }
    line("(call $__free (local.get " + node + "))");
    for (size_t i = 0; i < deferPlan.all.size(); i++) {
        if (deferPlan.all[i]->onFail && !failing) continue;
        line("(if (i32.eq (local.get " + code + ") (i32.const " + deferCode(deferPlan, i) + ")) (then");
        emitDeferredBody(i, failing);
        line(next + "))");
    }
    line(next + "))");
}

/** The local with the list as the loop with [body] begins; "" where a turn of it leaves nothing there to look after. */
std::string WasmCodegen::beginTurns(const std::vector<IrStmt>& body) {
    if (!deferPlan.listed || deferPlan.loopOf(body) < 0) return "";
    std::string mark = newTemp("i32");
    line("(local.set " + mark + " (local.get $__deferred))");
    return mark;
}

/**
 * A turn of the loop with [body] ends: what its blocks let go of leaves the list, and a turn that left a `defer` there leaves
 * what its variables hold too.
 */
void WasmCodegen::emitTurnEnd(const std::vector<IrStmt>& body, const std::string& mark) {
    if (mark.empty()) return;
    size_t index = (size_t)deferPlan.loopOf(body);
    const Deferred::Loop& loop = deferPlan.loops[index];
    std::string own = "(i32.const " + turnCode(deferPlan, index) + ")";
    line("(local.set $__deferred (call $__defer_drop (local.get $__deferred) (local.get " + mark + ") " + own + "))");
    if (!loop.looksBack) return;
    std::vector<std::pair<std::string, IrType>> kept = keptLocals(loop);
    std::string values;
    int32_t offset = 8;
    for (const auto& [local, type] : kept) {
        offset = alignTo(offset, wasmAlignment(type));
        values += " (" + wasmStore(type) + " offset=" + str(offset) + " (local.get $__deferred) (local.get " + local + "))";
        offset += wasmSize(type);
    }
    line("(if (i32.ne (local.get $__deferred) (local.get " + mark + ")) (then (if (i32.ne (i32.load offset=4 (local.get $__deferred)) " + own + ") (then");
    line("(local.set $__deferred (call $__defer (local.get $__deferred) " + own + " (i32.const " + str(offset) + ")))" + values + "))))");
}

/** The local with the list as a `try` begins; "" where the function keeps none. */
std::string WasmCodegen::beginTry() {
    if (!deferPlan.listed) return "";
    std::string mark = newTemp("i32");
    line("(local.set " + mark + " (local.get $__deferred))");
    return mark;
}

/** Lets go of the locals of [body] that a failure caught here left, the last first. */
void WasmCodegen::letGoOf(const std::vector<IrStmt>& body, const std::string& mark) {
    std::vector<size_t> left;
    for (const IrStmtDefer* defer : Deferred::in(body)) {
        if (defer->ended) left.push_back((size_t)deferPlan.indexOf(*defer));
    }
    if (left.empty() || renderingDefers) return;
    renderingDefers = true;
    if (!deferPlan.listed) {
        for (size_t k = left.size(); k-- > 0;) {
            std::string counter = "$__defer_" + str((long long)left[k]);
            line("(if (local.get " + counter + ") (then (local.set " + counter + " (i32.const 0))");
            emitDeferredBody(left[k], false);
            line("))");
        }
        renderingDefers = false;
        return;
    }
    // What waits for the function's end stays in the list, and is what the ones before it are linked from.
    std::string n = str(blockCounter++);
    std::string node = newTemp("i32");
    std::string from = newTemp("i32");
    std::string code = newTemp("i32");
    line("(local.set " + from + " (i32.const 0))");
    line("(block $caught_done_" + n + " (loop $caught_next_" + n);
    line("(local.set " + node + " (if (result i32) (local.get " + from + ") (then (i32.load (local.get " + from + "))) (else (local.get $__deferred))))");
    line("(br_if $caught_done_" + n + " (i32.eq (local.get " + node + ") (local.get " + mark + ")))");
    line("(local.set " + code + " (i32.load offset=4 (local.get " + node + ")))");
    for (size_t index : left) {
        line("(if (i32.eq (local.get " + code + ") (i32.const " + deferCode(deferPlan, index) + ")) (then");
        line("(if (local.get " + from + ") (then (i32.store (local.get " + from + ") (i32.load (local.get " + node +
             ")))) (else (local.set $__deferred (i32.load (local.get " + node + ")))))");
        line("(call $__free (local.get " + node + "))");
        emitDeferredBody(index, false);
        line("(br $caught_next_" + n + ")))");
    }
    line("(local.set " + from + " (local.get " + node + "))");
    line("(br $caught_next_" + n + ")))");
    renderingDefers = false;
}
