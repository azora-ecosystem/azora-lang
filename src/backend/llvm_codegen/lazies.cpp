// `lazy` bindings: the first read works the value out, and the closures and
// tasks that borrow the binding share it.

#include "backend/llvm_codegen.h"

#include "base/failure.h"
#include "base/text.h"
#include "ir/ir_optimizer.h"

using namespace azora;

std::string LlvmCodegen::lazyFlagName(const std::string& name) { return "__lazy_init_" + name; }

/** Whether [program] runs a block as a task. */
bool LlvmCodegen::startsTasks(const IrProgram& program) {
    bool starts = false;
    IrOptimizer walker;
    for (const IrTopLevel& item : program.items) {
        const IrTopLevelFunc* f = as<IrTopLevelFunc>(item);
        if (!f) continue;
        for (const IrStmt& stmt : f->function.body) {
            walker.forEachCall(stmt, [&](const IrExprCall& call) { starts = starts || call.name == "async" || call.name == "__launch"; });
        }
        if (starts) break;
    }
    return starts;
}

/** Declares the lazy [name], whose storage is in place, and forgets the value a turn of a loop before gave it. */
void LlvmCodegen::declareLazy(const std::string& name, const IrType& type, const IrExpr& initializer) {
    std::string flagType = lazyFlagType();
    const std::string* flag = allocaSlot(lazyFlagName(name), flagType);
    if (!flag) fail("lazy initialization flag for '" + name + "' was not allocated");
    LazyLocal lazy{type, initializer, localVars.at(name), LocalVar{*flag, flagType}, {}, {}};
    emit("  store " + flagType + " 0, " + flagType + "* " + *flag);
    // What destroys the value finds none where nothing read it.
    emit("  store " + lazy.slot.type + " " + defaultValue(type) + ", " + lazy.slot.type + "* " + lazy.slot.address);
    OrderedMap<std::string, IrType> refs;
    collectReferencedVars(initializer, refs);
    for (const auto& [ref, _] : refs) {
        const LocalVar* variable = localVar(ref);
        const LazyLocal* other = lazyLocals.get(ref);
        if (variable) lazy.inputs.push_back(LazyInput{ref, *variable, other ? std::make_shared<const LazyLocal>(*other) : nullptr});
        if (other || reactiveStorage.contains(slotKey(currentFunctionName, ref))) lazy.dependencies.add(ref);
    }
    lazyLocals.set(name, std::move(lazy));
}

/** Works out the lazy [name] unless that was done; nothing for any other variable. */
void LlvmCodegen::ensureLazyInitialized(const std::string& name) {
    const LazyLocal* found = lazyLocals.get(name);
    if (!found) return;
    LazyLocal lazy = *found;
    std::string flag = lazy.flag.type + "* " + lazy.flag.address;
    std::string loaded = nextTmp();
    std::string initialize = nextLabel("lazy_init");
    std::string ready = nextLabel("lazy_ready");
    if (!lazy.isShared()) {
        emit("  " + loaded + " = load i1, " + flag);
        emitTerminator("  br i1 " + loaded + ", label %" + ready + ", label %" + initialize);
        startBlock(initialize);
        emitLazyInitializer(lazy);
        emit("  store i1 1, " + flag);
        emitTerminator("  br label %" + ready);
        startBlock(ready);
        return;
    }
    // The first task to read it works it out; the others wait for that.
    lazyClaimHelper();
    std::string made = nextTmp();
    std::string claim = nextLabel("lazy_claim");
    emit("  " + loaded + " = load atomic i8, " + flag + " acquire, align 1");
    emit("  " + made + " = icmp eq i8 " + loaded + ", 2");
    emitTerminator("  br i1 " + made + ", label %" + ready + ", label %" + claim);
    startBlock(claim);
    std::string mine = nextTmp();
    emit("  " + mine + " = call i1 @__azora_lazy_claim(" + flag + ")");
    emitTerminator("  br i1 " + mine + ", label %" + initialize + ", label %" + ready);
    startBlock(initialize);
    // One that fails leaves it to the next reader.
    std::string failed = nextLabel("lazy_failed");
    errorHandlers.push_back(failed);
    emitLazyInitializer(lazy);
    errorHandlers.pop_back();
    emit("  store atomic i8 2, " + flag + " release, align 1");
    emitTerminator("  br label %" + ready);
    startBlock(failed);
    emit("  store atomic i8 0, " + flag + " release, align 1");
    emitFailure();
    startBlock(ready);
}

/** Stores the value of [lazy], worked out from the variables of the place it was written in. */
void LlvmCodegen::emitLazyInitializer(const LazyLocal& lazy) {
    std::unordered_map<std::string, LocalVar> variables = localVars;
    OrderedMap<std::string, LazyLocal> lazies = lazyLocals;
    for (const LazyInput& input : lazy.inputs) {
        localVars[input.name] = input.variable;
        if (input.lazy) lazyLocals.set(input.name, *input.lazy);
        else lazyLocals.remove(input.name);
    }
    std::string value = emitInitializerForDeclaredType(lazy.type, lazy.initializer);
    localVars = std::move(variables);
    lazyLocals = std::move(lazies);
    emit("  store " + lazy.slot.type + " " + value + ", " + lazy.slot.type + "* " + lazy.slot.address);
}

/** The lazy values to work out again once [changed] was written. */
OrderedSet<std::string> LlvmCodegen::invalidateLazyDependents(const std::string& changed, OrderedSet<std::string>* seen /*= nullptr*/) {
    OrderedSet<std::string> own;
    if (!seen) seen = &own;
    if (!seen->add(changed)) return {};
    OrderedSet<std::string> invalidated;
    std::vector<std::pair<std::string, LazyLocal>> entries = lazyLocals.entries;
    for (const auto& [name, lazy] : entries) {
        if (!lazy.dependencies.contains(changed)) continue;
        const std::string& type = lazy.flag.type;
        emit("  store " + type + " 0, " + type + "* " + lazy.flag.address);
        invalidated.add(name);
        for (const std::string& n : invalidateLazyDependents(name, seen)) invalidated.add(n);
    }
    return invalidated;
}

/** Adds to [captures] what working out [lazy], captured as [path], takes: whether it was done, and what it is worked out from. */
void LlvmCodegen::captureLazy(const std::string& path, const LazyLocal& lazy, std::vector<Capture>& captures) {
    captures.push_back(Capture{path + ".made", IrType{}, lazy.flag.type, true, IrType{}, lazy.flag.address});
    for (const LazyInput& input : lazy.inputs) {
        const LocalVar& variable = input.variable;
        captures.push_back(Capture{path + "." + input.name, variable.declared, variable.type, true, variable.declared, variable.address});
        if (input.lazy) captureLazy(path + "." + input.name, *input.lazy, captures);
    }
}

/** [lazy], captured as [path], as the body of the closure reaches it. */
LlvmCodegen::LazyLocal LlvmCodegen::capturedLazy(const std::string& path, const LazyLocal& lazy) const {
    LazyLocal captured = lazy;
    captured.slot = localVars.at(path);
    captured.flag = localVars.at(path + ".made");
    for (LazyInput& input : captured.inputs) {
        std::string source = path + "." + input.name;
        input.variable = localVars.at(source);
        if (input.lazy) input.lazy = std::make_shared<const LazyLocal>(capturedLazy(source, *input.lazy));
    }
    return captured;
}

/** Makes the lazy values among [captures] ones of the closure body, whose captures have their places in it. */
void LlvmCodegen::bindCapturedLazies(const std::vector<Capture>& captures) {
    for (const Capture& capture : captures) {
        if (capture.lazy) lazyLocals.set(capture.name, capturedLazy(capture.name, *capture.lazy));
    }
}

/** `__azora_lazy_claim(state)`: whether the caller is to work the value out; it waits for another that is at it. */
void LlvmCodegen::lazyClaimHelper() {
    if (usesLazyClaim) return;
    usesLazyClaim = true;
    usesUsleep = true;
    deferredFunctions.push_back(trimIndent(R"LL(
define i1 @__azora_lazy_claim(i8* %state) {
entry:
  br label %attempt
attempt:
  %seen = cmpxchg i8* %state, i8 0, i8 1 acquire acquire
  %was = extractvalue { i8, i1 } %seen, 0
  %mine = extractvalue { i8, i1 } %seen, 1
  br i1 %mine, label %claimed, label %taken
taken:
  %made = icmp eq i8 %was, 2
  br i1 %made, label %done, label %wait
wait:
  %status = call i32 @usleep(i32 50)
  br label %attempt
claimed:
  ret i1 true
done:
  ret i1 false
}
)LL"));
}
