// Variables a closure borrows, which live in memory, and `lazy` bindings: the
// first read works the value out, and the closures that borrow the binding
// share it.

#include "backend/wasm_codegen.h"

#include "base/collections.h"
#include "base/failure.h"
#include "base/text.h"
#include "ir/ir_optimizer.h"

using namespace azora;

/** Finds the variables declared in [body] that closures in it borrow, with what the lazy ones are worked out from. */
void WasmCodegen::gatherBorrowed(const std::vector<IrStmt>& body) {
    borrowedLocals = OrderedSet<std::string>();
    IrOptimizer walker;
    for (const IrStmt& stmt : body) {
        walker.forEachLambda(stmt, [&](const IrExprLambda& lambda) {
            for (const std::string& name : lambda.byRefCaptures.items) borrowedLocals.add(name);
            if (lambda.allCapturesByRef) collectReferencedVars(lambda.body, borrowedLocals);
        });
    }
    if (borrowedLocals.empty()) return;
    OrderedMap<std::string, OrderedSet<std::string>> inputs;
    walker.forEachLazy(body, [&](const std::string& name, const IrExpr& initializer) {
        OrderedSet<std::string> read;
        collectReferencedVars(initializer, read);
        inputs.set(name, std::move(read));
    });
    // What is added on the way is looked at in turn.
    for (size_t i = 0; i < borrowedLocals.items.size(); i++) {
        const OrderedSet<std::string>* read = inputs.get(borrowedLocals.items[i]);
        if (read) for (const std::string& input : read->items) borrowedLocals.add(input);
    }
}

/** Declares the variable [name], in a place of its own in memory where a closure borrows it. */
void WasmCodegen::declareVariable(const std::string& name, const IrType& type) {
    declareLocal(name, type);
    if (!borrowedLocals.contains(name)) return;
    usesAlloc = true;
    const std::string* known = boxedLocals.get(name);
    std::string box = known ? *known : removePrefix(newTemp("i32"), "$");
    line(cat({"(local.set $", box, " (call $__alloc (i32.const ", str(wasmSize(type)), ")))"}));
    boxedLocals.set(name, box);
}

/** Moves the parameter [param] to memory where a closure borrows it. */
void WasmCodegen::boxParameter(const IrParam& param) {
    if (!borrowedLocals.contains(param.first)) return;
    declareVariable(param.first, param.second);
    line(storeVariable(param.first, param.second, "(local.get $" + param.first + ")"));
}

/** What the variable [name] holds, read as [type]; a lazy one as it stands. */
std::string WasmCodegen::loadVariable(const std::string& name, const IrType& type) {
    const ReactiveStorage* alias = reactiveAliases.get(name);
    std::string target = alias ? alias->valueGlobal : name;
    if (const std::string* boxed = boxedLocals.get(target)) return cat({"(", wasmLoad(type), " (local.get $", *boxed, "))"});
    bool global = alias != nullptr || (globalTypes.contains(target) && !localIrTypes.contains(target));
    return std::string("(") + (global ? "global.get" : "local.get") + " $" + target + ")";
}

/** Declares the lazy [name], and forgets the value a turn of a loop before gave it. */
void WasmCodegen::declareLazy(const std::string& name, const IrType& type, const IrExpr& initializer) {
    LazyLocal lazy{type, initializer, "__lazy_init_" + name, {}, {}};
    OrderedSet<std::string> read;
    collectReferencedVars(initializer, read);
    for (const std::string& input : read.items) {
        const LazyLocal* other = lazyLocals.get(input);
        const std::string* box = boxedLocals.get(input);
        if (const IrType* declared = localIrTypes.get(input)) {
            lazy.inputs.push_back(LazyInput{input, *declared, box ? std::optional<std::string>(*box) : std::nullopt,
                                            other ? std::make_shared<const LazyLocal>(*other) : nullptr});
        }
        if (other || reactiveAliases.contains(input)) lazy.dependencies.add(input);
    }
    if (borrowedLocals.contains(name)) borrowedLocals.add(lazy.flag);
    declareVariable(lazy.flag, IrTypes::boolean());
    line(storeVariable(lazy.flag, IrTypes::boolean(), "(i32.const 0)"));
    // What destroys the value finds none where nothing read it.
    declareVariable(name, type);
    line(storeVariable(name, type, wasmZero(type)));
    lazyLocals.set(name, std::move(lazy));
}

/** What works out the lazy [name] unless that was done, to run where it is read; "" for any other variable. */
std::string WasmCodegen::lazyInitialization(const std::string& name) {
    const LazyLocal* found = lazyLocals.get(name);
    if (found == nullptr) return "";
    LazyLocal lazy = *found;
    std::string test = loadVariable(lazy.flag, IrTypes::boolean());
    std::string done = storeVariable(lazy.flag, IrTypes::boolean(), "(i32.const 1)");
    // A closure that reads it may have variables of the same names.
    OrderedMap<std::string, std::string> boxes = boxedLocals;
    OrderedMap<std::string, IrType> types = localIrTypes;
    OrderedMap<std::string, LazyLocal> lazies = lazyLocals;
    for (const LazyInput& input : lazy.inputs) {
        if (input.box) boxedLocals.set(input.name, *input.box);
        localIrTypes.set(input.name, input.type);
        if (input.lazy) lazyLocals.set(input.name, *input.lazy);
        else lazyLocals.remove(input.name);
    }
    // Statements the value needs first run in here too.
    std::string written = std::move(out);
    out.clear();
    std::string value = emitAs(lazy.initializer, lazy.type);
    std::string before = std::move(out);
    out = std::move(written);
    boxedLocals = std::move(boxes);
    for (const auto& [local, type] : localIrTypes) {
        if (!types.contains(local)) types.set(local, type);
    }
    localIrTypes = std::move(types);
    lazyLocals = std::move(lazies);
    return cat({"(if (i32.eqz ", test, ") (then ", before, storeVariable(name, lazy.type, value), " ", done, "))"});
}

OrderedSet<std::string> WasmCodegen::invalidateLazyDependents(const std::string& changed) {
    std::unordered_set<std::string> seen;
    return invalidateLazyDependents(changed, seen);
}

/** The lazy values to work out again once [changed] was written. */
OrderedSet<std::string> WasmCodegen::invalidateLazyDependents(const std::string& changed, std::unordered_set<std::string>& seen) {
    if (!seen.insert(changed).second) return {};
    OrderedSet<std::string> invalidated;
    for (size_t i = 0; i < lazyLocals.size(); i++) {
        std::string name = lazyLocals.entries[i].first;
        LazyLocal lazy = lazyLocals.entries[i].second;
        if (!lazy.dependencies.contains(changed)) continue;
        line(storeVariable(lazy.flag, IrTypes::boolean(), "(i32.const 0)"));
        invalidated.add(name);
        for (const std::string& further : invalidateLazyDependents(name, seen)) invalidated.add(further);
    }
    return invalidated;
}

/** Captures what working out [lazy], captured as [path], takes: whether it was done, and what it is worked out from. */
void WasmCodegen::captureLazy(const std::string& path, const LazyLocal& lazy, const std::function<void(ClosureCapture)>& capture) {
    capture(ClosureCapture{path + ".made", IrTypes::boolean(), 0, true, *boxedLocals.get(lazy.flag)});
    for (const LazyInput& input : lazy.inputs) {
        if (!input.box) fail("'" + input.name + "' is borrowed by a closure and has no place in memory");
        capture(ClosureCapture{path + "." + input.name, input.type, 0, true, *input.box});
        if (input.lazy) captureLazy(path + "." + input.name, *input.lazy, capture);
    }
}

/** [lazy], captured as [path], as the body of the closure reaches it. */
WasmCodegen::LazyLocal WasmCodegen::capturedLazy(const std::string& path, const LazyLocal& lazy) const {
    LazyLocal captured = lazy;
    captured.flag = path + ".made";
    for (LazyInput& input : captured.inputs) {
        std::string source = path + "." + input.name;
        input.box = *boxedLocals.get(source);
        if (input.lazy) input.lazy = std::make_shared<const LazyLocal>(capturedLazy(source, *input.lazy));
    }
    return captured;
}
