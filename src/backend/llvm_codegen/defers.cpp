// LlvmCodegen: `defer`. Every way out of a function runs what was reached, the last first. A counter for each `defer` is enough
// where none stands in a loop; where one does, the function keeps a list (see ir/deferred.h): a block for each `defer` reached,
// and one with what the kept variables held as each turn ended.
#include "backend/llvm_codegen.h"

#include "base/failure.h"
#include "base/text.h"

namespace azora {

/** The code of the `defer` at [index] in the list: odd for one the end of its block makes needless. */
static long long deferCode(const Deferred::Plan& plan, size_t index) { return 2 * (long long)index + (plan.all[index]->ended ? 1 : 0); }

/** The code of a turn of the loop at [index] in the list. */
static long long turnCode(const Deferred::Plan& plan, size_t index) { return 2 * (long long)(plan.all.size() + index); }

/** Gives the `defer`s in [body] their counters, or the function its list. */
void LlvmCodegen::prepareDefers(const std::vector<IrStmt>& body) {
    defers = Defers{Deferred::planOf(body), {}, {}, false};
    defers.bindings.resize(defers.plan.all.size());
    if (defers.plan.listed) {
        usesDeferList = usesAllocatorRuntime = true;
        emit("  %deferred = alloca i8*");
        emit("  store i8* null, i8** %deferred");
        emit("  %deferred.link = alloca i8**");
        return;
    }
    for (size_t i = 0; i < defers.plan.all.size(); i++) {
        std::string counter = "%defer." + str((int)i);
        emit("  " + counter + " = alloca i32");
        emit("  store i32 0, i32* " + counter);
    }
}

/** Reaching a `defer` registers it once more. */
void LlvmCodegen::emitDeferRegistration(const IrStmtDefer& stmt) {
    int32_t index = defers.plan.indexOf(stmt);
    if (index < 0) fail("LLVM cannot lower a 'defer' outside a function body yet");
    std::optional<OrderedMap<std::string, LocalVar>>& bindings = defers.bindings[(size_t)index];
    if (!bindings) {
        OrderedMap<std::string, IrType> named;
        collectReferencedVars(stmt.body, named);
        bindings.emplace();
        for (const auto& [name, _] : named) {
            if (const LocalVar* local = localVar(name)) bindings->set(name, *local);
        }
    }
    if (defers.plan.listed) {
        emit("  " + nextTmp() + " = call i8* @__azora_defer(i8** %deferred, i64 " + str(deferCode(defers.plan, (size_t)index)) + ", i64 16)");
        return;
    }
    std::string counter = "%defer." + str(index);
    std::string count = nextTmp();
    emit("  " + count + " = load i32, i32* " + counter);
    std::string raised = nextTmp();
    emit("  " + raised + " = add i32 " + count + ", 1");
    emit("  store i32 " + raised + ", i32* " + counter);
}

/** Emits the body of the `defer` at [index], where its names stand for what they did there. */
void LlvmCodegen::emitDeferredBody(size_t index, bool failing) {
    const IrStmtDefer& stmt = *defers.plan.all[index];
    std::vector<std::pair<std::string, std::optional<LocalVar>>> shadowed;
    if (const std::optional<OrderedMap<std::string, LocalVar>>& bindings = defers.bindings[index]) {
        for (const auto& [name, binding] : *bindings) {
            const LocalVar* previous = localVar(name);
            shadowed.emplace_back(name, previous ? std::optional<LocalVar>(*previous) : std::nullopt);
            localVars[name] = binding;
        }
    }
    emitStmts(stmt.body);
    for (const auto& [name, previous] : shadowed) {
        if (!previous) {
            localVars.erase(name);
        } else {
            localVars[name] = *previous;
        }
    }
    // `rescue`: the error it ran for is handled.
    if (failing && stmt.suppress) {
        usesErrorSlot = true;
        emit("  store i8* null, i8** @__azora_err");
    }
}

void LlvmCodegen::emitDeferred(bool failing) {
    if (defers.running || defers.plan.all.empty()) return;
    std::unordered_map<std::string, LocalVar> exitLocals = localVars;
    // Every defer is emitted at every exit, including exits preceding its
    // registration; the body still needs valid addresses for locals declared later.
    for (const auto& [_, slot] : allocaSlots) {
        if (!localVars.count(slot.name)) localVars[slot.name] = LocalVar{slot.reg, slot.type};
    }
    defers.running = true;
    try {
        if (defers.plan.listed) emitListedDefers(failing);
        else emitCountedDefers(failing);
    } catch (...) {
        defers.running = false;
        localVars = std::move(exitLocals);
        throw;
    }
    defers.running = false;
    localVars = std::move(exitLocals);
}

/** Each `defer` as often as it was reached, the last in source order first. */
void LlvmCodegen::emitCountedDefers(bool failing) {
    for (size_t k = defers.plan.all.size(); k-- > 0;) {
        if (defers.plan.all[k]->onFail && !failing) continue;
        std::string counter = "%defer." + str((int)k);
        std::string check = nextLabel("defer.check");
        std::string run = nextLabel("defer.run");
        std::string done = nextLabel("defer.done");
        emitTerminator("  br label %" + check);
        startBlock(check);
        std::string count = nextTmp();
        emit("  " + count + " = load i32, i32* " + counter);
        std::string pending = nextTmp();
        emit("  " + pending + " = icmp sgt i32 " + count + ", 0");
        emitTerminator("  br i1 " + pending + ", label %" + run + ", label %" + done);
        startBlock(run);
        std::string drained = nextTmp();
        emit("  " + drained + " = sub i32 " + count + ", 1");
        emit("  store i32 " + drained + ", i32* " + counter);
        emitDeferredBody(k, failing);
        if (!terminated) emitTerminator("  br label %" + check);
        startBlock(done);
    }
}

/** The slots of the variables [loop] keeps, each with its type. */
std::vector<LlvmCodegen::LocalVar> LlvmCodegen::keptSlots(const Deferred::Loop& loop) {
    std::vector<LocalVar> slots;
    auto add = [&](const std::string& name, const std::string& type) {
        if (const std::string* slot = allocaSlot(name, type)) slots.push_back(LocalVar{*slot, type});
    };
    for (const Deferred::Kept& kept : loop.kept) {
        if (irIs<IrTypeNothing>(kept.type)) continue;
        add(kept.name, mapType(kept.type));
        if (kept.lazy) add(lazyFlagName(kept.name), lazyFlagType());
    }
    return slots;
}

/** The type of the block that keeps [slots]: the block before it, its code, then each value. */
std::string LlvmCodegen::turnType(const std::vector<LocalVar>& slots) {
    std::string type = "{ i8*, i64";
    for (const LocalVar& slot : slots) type += ", " + slot.type;
    return type + " }";
}

/** Copies [slots] into the block [node], or back out of it. */
void LlvmCodegen::copyTurn(const std::string& node, const std::vector<LocalVar>& slots, bool back) {
    std::string type = turnType(slots);
    std::string typed = nextTmp();
    emit("  " + typed + " = bitcast i8* " + node + " to " + type + "*");
    for (size_t i = 0; i < slots.size(); i++) {
        const LocalVar& slot = slots[i];
        std::string part = nextTmp();
        emit("  " + part + " = getelementptr " + type + ", " + type + "* " + typed + ", i32 0, i32 " + str((int)i + 2));
        std::string value = nextTmp();
        // A block is aligned to sixteen bytes, which a wider vector may ask more than.
        std::string kept = slot.type + "* " + part;
        emit("  " + value + " = load " + slot.type + ", " + (back ? kept + ", align 8" : slot.type + "* " + slot.address));
        emit("  store " + slot.type + " " + value + ", " + (back ? slot.type + "* " + slot.address : kept + ", align 8"));
    }
}

/** What the list holds, the last first; a turn's block puts back what the variables held as it ended. */
void LlvmCodegen::emitListedDefers(bool failing) {
    const Deferred::Plan& plan = defers.plan;
    // Nothing waits of a loop the function did not come to yet, nor of a `defer` outside one.
    auto reached = [&](size_t index) {
        if (defers.bindings[index]) return true;
        for (int32_t loop : defers.begun.items) {
            if (plan.loops[(size_t)loop].defers.contains((int32_t)index)) return true;
        }
        return false;
    };
    std::string check = nextLabel("defer.check");
    std::string run = nextLabel("defer.run");
    std::string gone = nextLabel("defer.gone");
    std::string done = nextLabel("defer.done");
    emitTerminator("  br label %" + check);
    startBlock(check);
    std::string node = nextTmp();
    emit("  " + node + " = load i8*, i8** %deferred");
    std::string none = nextTmp();
    emit("  " + none + " = icmp eq i8* " + node + ", null");
    emitTerminator("  br i1 " + none + ", label %" + done + ", label %" + run);
    startBlock(run);
    unlinkDefer("%deferred", node);
    std::string code = deferCodeOf(node);
    std::string cases;
    std::vector<std::pair<size_t, std::string>> bodies;
    std::vector<std::pair<size_t, std::string>> turns;
    for (size_t i = 0; i < plan.all.size(); i++) {
        if ((plan.all[i]->onFail && !failing) || !reached(i)) continue;
        bodies.emplace_back(i, nextLabel("defer.body"));
        cases += " i64 " + str(deferCode(plan, i)) + ", label %" + bodies.back().second;
    }
    for (size_t i = 0; i < plan.loops.size(); i++) {
        if (!plan.loops[i].looksBack || !defers.begun.contains((int32_t)i)) continue;
        turns.emplace_back(i, nextLabel("defer.turn"));
        cases += " i64 " + str(turnCode(plan, i)) + ", label %" + turns.back().second;
    }
    emitTerminator("  switch i64 " + code + ", label %" + gone + " [" + cases + " ]");
    for (const auto& [index, label] : bodies) {
        startBlock(label);
        emit("  call void @__azora_free(i8* " + node + ")");
        emitDeferredBody(index, failing);
        if (!terminated) emitTerminator("  br label %" + check);
    }
    for (const auto& [index, label] : turns) {
        startBlock(label);
        copyTurn(node, keptSlots(plan.loops[index]), true);
        emitTerminator("  br label %" + gone);
    }
    startBlock(gone);
    emit("  call void @__azora_free(i8* " + node + ")");
    emitTerminator("  br label %" + check);
    startBlock(done);
}

/** The code of the block [node] of the list. */
std::string LlvmCodegen::deferCodeOf(const std::string& node) {
    std::string at = nextTmp();
    emit("  " + at + " = getelementptr i8, i8* " + node + ", i64 8");
    std::string slot = nextTmp();
    emit("  " + slot + " = bitcast i8* " + at + " to i64*");
    std::string code = nextTmp();
    emit("  " + code + " = load i64, i64* " + slot);
    return code;
}

/** Takes the block [node] out of the list, whose place in it is [link]. */
void LlvmCodegen::unlinkDefer(const std::string& link, const std::string& node) {
    std::string slot = nextTmp();
    emit("  " + slot + " = bitcast i8* " + node + " to i8**");
    std::string before = nextTmp();
    emit("  " + before + " = load i8*, i8** " + slot);
    emit("  store i8* " + before + ", i8** " + link);
}

/** The list as the loop with [body] begins; "" where a turn of it leaves nothing there to look after. */
std::string LlvmCodegen::beginTurns(const std::vector<IrStmt>& body) {
    int32_t loop = defers.plan.listed ? defers.plan.loopOf(body) : -1;
    if (loop < 0) return "";
    defers.begun.add(loop);
    std::string mark = nextTmp();
    emit("  " + mark + " = load i8*, i8** %deferred");
    return mark;
}

/** Where a turn of the loop marked by [mark] goes as it ends, on its way to [next]. */
std::string LlvmCodegen::turnEnd(const std::string& mark, const std::string& next) { return mark.empty() ? next : nextLabel("turn_end"); }

/**
 * A turn of the loop with [body] ends at [label] and goes on to [next]: what its blocks let go of leaves the list, and a turn that
 * left a `defer` there leaves what its variables hold too.
 */
void LlvmCodegen::emitTurnEnd(const std::vector<IrStmt>& body, const std::string& mark, const std::string& label, const std::string& next) {
    if (mark.empty()) return;
    int32_t index = defers.plan.loopOf(body);
    const Deferred::Loop& loop = defers.plan.loops[(size_t)index];
    startBlock(label);
    std::string own = str(turnCode(defers.plan, (size_t)index));
    emit("  call void @__azora_defer_drop(i8** %deferred, i8* " + mark + ", i64 " + own + ")");
    if (!loop.looksBack) return emitTerminator("  br label %" + next);
    std::string look = nextLabel("turn_look");
    std::string keep = nextLabel("turn_keep");
    std::string last = nextTmp();
    emit("  " + last + " = load i8*, i8** %deferred");
    std::string same = nextTmp();
    emit("  " + same + " = icmp eq i8* " + last + ", " + mark);
    emitTerminator("  br i1 " + same + ", label %" + next + ", label %" + look);
    startBlock(look);
    std::string code = deferCodeOf(last);
    std::string before = nextTmp();
    emit("  " + before + " = icmp eq i64 " + code + ", " + own);
    emitTerminator("  br i1 " + before + ", label %" + next + ", label %" + keep);
    startBlock(keep);
    std::vector<LocalVar> slots = keptSlots(loop);
    std::string type = turnType(slots);
    std::string node = nextTmp();
    emit("  " + node + " = call i8* @__azora_defer(i8** %deferred, i64 " + own + ", i64 ptrtoint (" + type + "* getelementptr (" + type + ", " + type +
         "* null, i32 1) to i64))");
    copyTurn(node, slots, false);
    emitTerminator("  br label %" + next);
}

/** The list as a `try` begins; "" where the function keeps none. */
std::string LlvmCodegen::beginTry() {
    if (!defers.plan.listed) return "";
    std::string mark = nextTmp();
    emit("  " + mark + " = load i8*, i8** %deferred");
    return mark;
}

/** Lets go of the locals of [body] that a failure caught here left, the last first. */
void LlvmCodegen::letGoOf(const std::vector<IrStmt>& body, const std::string& mark) {
    std::vector<size_t> left;
    for (const IrStmtDefer* defer : Deferred::in(body)) {
        if (defer->ended) left.push_back((size_t)defers.plan.indexOf(*defer));
    }
    if (left.empty() || defers.running) return;
    defers.running = true;
    std::string check = nextLabel("caught.check");
    std::string done = nextLabel("caught.done");
    if (!defers.plan.listed) {
        for (size_t k = left.size(); k-- > 0;) {
            std::string counter = "%defer." + str((int)left[k]);
            std::string run = nextLabel("caught.run");
            std::string next = nextLabel("caught.next");
            std::string count = nextTmp();
            emit("  " + count + " = load i32, i32* " + counter);
            std::string pending = nextTmp();
            emit("  " + pending + " = icmp sgt i32 " + count + ", 0");
            emitTerminator("  br i1 " + pending + ", label %" + run + ", label %" + next);
            startBlock(run);
            emit("  store i32 0, i32* " + counter);
            emitDeferredBody(left[k], false);
            emitTerminator("  br label %" + next);
            startBlock(next);
        }
        defers.running = false;
        return;
    }
    // What waits for the function's end stays in the list.
    std::string look = nextLabel("caught.look");
    std::string stay = nextLabel("caught.stay");
    emit("  store i8** %deferred, i8*** %deferred.link");
    emitTerminator("  br label %" + check);
    startBlock(check);
    std::string link = nextTmp();
    emit("  " + link + " = load i8**, i8*** %deferred.link");
    std::string node = nextTmp();
    emit("  " + node + " = load i8*, i8** " + link);
    std::string end = nextTmp();
    emit("  " + end + " = icmp eq i8* " + node + ", " + mark);
    emitTerminator("  br i1 " + end + ", label %" + done + ", label %" + look);
    startBlock(look);
    std::string code = deferCodeOf(node);
    std::string cases;
    std::vector<std::string> labels;
    for (size_t index : left) {
        labels.push_back(nextLabel("caught.run"));
        cases += " i64 " + str(deferCode(defers.plan, index)) + ", label %" + labels.back();
    }
    emitTerminator("  switch i64 " + code + ", label %" + stay + " [" + cases + " ]");
    for (size_t k = 0; k < left.size(); k++) {
        startBlock(labels[k]);
        unlinkDefer(link, node);
        emit("  call void @__azora_free(i8* " + node + ")");
        emitDeferredBody(left[k], false);
        emitTerminator("  br label %" + check);
    }
    startBlock(stay);
    std::string further = nextTmp();
    emit("  " + further + " = bitcast i8* " + node + " to i8**");
    emit("  store i8** " + further + ", i8*** %deferred.link");
    emitTerminator("  br label %" + check);
    startBlock(done);
    defers.running = false;
}

}  // namespace azora
