// WasmCodegen: the module - what the program declares, then the functions,
// imports, globals, runtime pieces and data, in module order.
#include "backend/wasm_codegen.h"

#include "backend/bit_ops.h"
#include "backend/wasm_utf8_runtime.h"
#include "base/failure.h"
#include "base/text.h"
#include "ir/mangling.h"
#include "ir/text_cleanup.h"

#include <algorithm>

namespace azora {

namespace {

/** Where string constants start in linear memory; the heap follows them. */
constexpr int32_t STRING_BASE = 1024;

}  // namespace

// static
std::string WasmCodegen::cat(std::initializer_list<std::string_view> pieces) {
    size_t size = 0;
    for (std::string_view piece : pieces) size += piece.size();
    std::string text;
    text.reserve(size);
    for (std::string_view piece : pieces) text += piece;
    return text;
}

std::string WasmCodegen::generate(const IrProgram& source) {
    auto cleaned = TextCleanup::lower(arena, source);
    const auto& program = cleaned.program;
    bool patch = live && live->heapBase;
    if (live) live->layout = cleaned.facts.quiet.items;
    out.clear();
    indent = 0;
    structs.clear();
    structDefinitions.clear();
    ownershipDrops.clear();
    variantShapes.clear();
    variantCleanups.clear();
    usesVariantDrop = false;
    for (const IrVariantShape& shape : program.variants) variantShapes.emplace(shape.name, &shape);
    elementsTold.clear();
    elementKinds.clear();
    isolatedCopies.clear();
    layouts.clear();
    globalTypes.clear();
    stringConsts.clear();
    constCursor = patch ? live->cursor : STRING_BASE;
    if (patch) stringConsts = live->literals;
    usesAlloc = false;
    growsArrays = false;
    usesDeferList = false;
    usesConcat = false;
    usesOwnForeign = false;
    usesTextKeep = false;
    usesDescribedSlots = false;
    lentValues.clear();
    returnableValues.clear();
    usesStrEq = false;
    usesTraceSink = false;
    usesNullableStrEq = false;
    usesOptionalCell = false;
    usesWideOptionalCell = false;
    usesStrCmp = false;
    usesStrHash = false;
    usesRepeat = false;
    usesFmod = false;
    usesWide = false;
    usesIntToStr = false;
    usesLongToStr = false;
    usesUtf8 = false;
    roundedMathUsed.clear();
    usesIsCheck = false;
    neededIntrinsics.clear();
    externs.clear();
    neededExterns.clear();
    injectedSingletons.clear();
    injectedFunctions.clear();
    reactiveStorage.clear();
    reactiveAliases.clear();
    closureTypes.clear();
    closureFunctions.clear();
    failableFunctions.clear();
    errorHandlers.clear();
    usesErrorSlot = false;

    for (const IrTopLevel& item : program.items) {
        if (const IrTopLevelStruct* s = as<IrTopLevelStruct>(item)) {
            structs[s->name] = &s->fields;
            structDefinitions[s->name] = s;
            if (s->isUnion) unions.insert(s->name);
        }
    }
    for (const IrTopLevel& item : program.items) {
        if (const IrTopLevelExtern* e = as<IrTopLevelExtern>(item)) externs.set(e->name, e);
    }
    programFunctions.clear();
    std::vector<IrStmt> globals = program.globals();
    for (const IrStmt& stmt : globals) {
        if (const IrStmtVarDecl* s = as<IrStmtVarDecl>(stmt)) globalTypes.set(s->name, s->type);
        if (const IrStmtFinDecl* s = as<IrStmtFinDecl>(stmt)) globalTypes.set(s->name, s->type);
        if (const IrStmtLetDecl* s = as<IrStmtLetDecl>(stmt)) globalTypes.set(s->name, s->type);
    }

    std::vector<const IrFunction*> funcs;
    for (const IrTopLevel& item : program.items) {
        if (const IrTopLevelFunc* f = as<IrTopLevelFunc>(item)) {
            if (f->function.isLibrary && Intrinsics::isRuntime(f->function.name)) continue;
            funcs.push_back(&f->function);
            programFunctions.insert(f->function.name);
        }
    }
    functionParams.clear();
    placeParams.clear();
    sharedParams.clear();
    lentGlobals.clear();
    lentParameters.clear();
    functionResults.clear();
    specTables.clear();
    specTypeIds.clear();
    neededDispatchers.clear();
    for (const IrSpecTable& table : program.specTables) specTables[table.specName] = &table;
    ownsTuples = program.ownsTuples;
    elementReads = ElementReads(funcs);
    declaredTypeNames.clear();
    for (const IrTopLevel& item : program.items) {
        if (const IrTopLevelStruct* s = as<IrTopLevelStruct>(item)) declaredTypeNames.insert(s->name);
        if (const IrTopLevelEnum* e = as<IrTopLevelEnum>(item)) declaredTypeNames.insert(e->name);
    }
    for (const IrSpecTable& table : program.specTables) declaredTypeNames.insert(table.specName);
    for (const std::string& slot : program.ownedSlots) declaredTypeNames.insert(slot);
    OrderedSet<std::string> implementers;
    for (const IrSpecTable& table : program.specTables) {
        for (const IrSpecImpl& impl : table.impls) implementers.add(impl.typeName);
    }
    std::vector<std::string> sortedImplementers(implementers.begin(), implementers.end());
    std::stable_sort(sortedImplementers.begin(), sortedImplementers.end(),
                     [](const std::string& a, const std::string& b) { return compareUtf16(a, b) < 0; });
    for (size_t index = 0; index < sortedImplementers.size(); index++) {
        specTypeIds[sortedImplementers[index]] = (int32_t)index + 1;
    }
    for (const IrFunction* func : funcs) {
        std::vector<IrType> types;
        for (const IrParam& p : func->params) types.push_back(p.second);
        functionParams[func->name] = std::move(types);
        functionResults[func->name] = func->returnType;
        if (!func->placeParams.empty()) placeParams[func->name] = func->placeParams;
        for (int32_t index : func->refParams) {
            if (!func->exclusiveParams.contains(index)) sharedParams[func->name].add(index);
        }
        if (func->isFailable) failableFunctions.insert(func->name);
    }
    for (const auto& [name, extern_] : externs) {
        std::vector<IrType> types;
        for (const IrParam& p : extern_->params) types.push_back(p.second);
        functionParams[name] = std::move(types);
        functionResults[name] = extern_->returnType;
    }
    for (const IrFunction* func : funcs) collectReactiveStorage(func->name, func->body);
    std::unordered_set<std::string> storedGlobals;
    for (const auto& [_, storage] : reactiveStorage) {
        if (!storedGlobals.insert(storage.valueGlobal).second) continue;
        globalTypes.set(storage.valueGlobal, storage.type);
        globalTypes.set(storage.initGlobal, IrTypes::boolean());
    }

    // Dispatch entries precede the append-only closure slots.
    std::string dispatch;
    std::string bodies;
    int32_t slots = 0;
    if (live) {
        for (const auto* f : funcs) {
            if (f->name == "main") continue;
            std::string id = str(slots++);
            std::string type = "$__live_type." + id;
            std::string signature, params, args;
            for (size_t i = 0; i < f->params.size(); ++i) {
                auto t = wasmType(f->params[i].second);
                auto name = "$a" + str((long long)i);
                signature += " (param " + t + ")";
                params += " (param " + name + " " + t + ")";
                args += " (local.get " + name + ")";
            }
            std::string result = hasFunctionResult(f->returnType) ? cat({" (result ", wasmType(f->returnType), ")"}) : "";
            live->layout.push_back(f->name + signature + result);
            dispatch += "  (type " + type + " (func" + signature + result + "))\n";
            dispatch += "  (func $" + f->name + params + result + "\n    (call $__live_poll)\n"
                        "    (call_indirect (type " + type + ")" + args + " (i32.const " + id + ")))\n";
            bodies += " $__live_body." + f->name;
        }
        if (!patch) live->tableSize = slots;
    }

    // Emit function bodies first (interns strings, sets runtime flags).
    std::string funcText;
    for (const IrFunction* f : funcs) funcText += emitFunction(*f);
    lentParameters.clear();
    borrowedLocals = OrderedSet<std::string>();
    std::string globalInitText = emitGlobalInitializer(globals);
    size_t closureIndex = 0;
    while (closureIndex < closureFunctions.size()) {
        ClosureFunction closure = closureFunctions[closureIndex++];
        funcText += emitClosureFunction(closure);
    }
    for (size_t i = 0; i < neededDispatchers.size(); i++) {
        auto [name, dispatch] = neededDispatchers.entries[i];
        funcText += renderDispatcher(name, *dispatch.first, *dispatch.second);
    }
    size_t copyIndex = 0;
    while (copyIndex < isolatedCopies.size()) {
        auto [key, copy] = isolatedCopies.entries[copyIndex++];
        funcText += renderIsolatedCopy(copy.first, copy.second, startsWith(key, BLOCK_ONLY));
    }
    // Each of these may ask for another.
    size_t dropIndex = 0;
    size_t toldIndex = 0;
    size_t kindIndex = 0;
    while (dropIndex < ownershipDrops.size() || toldIndex < elementsTold.size() || kindIndex < elementKinds.size()) {
        if (dropIndex < ownershipDrops.size()) {
            std::pair<std::string, IrType> drop = ownershipDrops.entries[dropIndex++].second;
            funcText += renderOwnershipDrop(drop.first, drop.second);
        } else if (toldIndex < elementsTold.size()) {
            std::pair<std::string, IrType> told = elementsTold.entries[toldIndex++].second;
            funcText += renderElementsTold(told.first, told.second);
        } else {
            ElementKind kind = elementKinds.entries[kindIndex++].second;
            funcText += renderElementsDrop(kind);
        }
    }
    if (usesVariantDrop) funcText += renderVariantDrop();
    const IrFunction* mainWithArguments = nullptr;
    for (const IrFunction* f : funcs) {
        if (f->name == "main" && !f->isLibrary && !f->params.empty()) mainWithArguments = f;
    }
    if (mainWithArguments) funcText += emitMainEntry(*mainWithArguments);

    std::string sb;
    sb += "(module\n";
    if (live) {
        sb += R"(  (import "live" "poll" (func $__live_poll))
  (import "live" "delay" (func $__live_delay (param i32)))
)";
    }
    sb += "  (import \"env\" \"print_i32\" (func $print_i32 (param i32)))\n";
    sb += "  (import \"env\" \"print_i64\" (func $print_i64 (param i64)))\n";
    sb += "  (import \"env\" \"print_f64\" (func $print_f64 (param f64)))\n";
    sb += "  (import \"env\" \"print_f32\" (func $print_f32 (param f32)))\n";
    sb += "  (import \"env\" \"print_bool\" (func $print_bool (param i32)))\n";
    sb += "  (import \"env\" \"print_str\" (func $print_str (param i32)))\n";
    sb += "  (import \"env\" \"write_i32\" (func $write_i32 (param i32)))\n";
    sb += "  (import \"env\" \"write_i64\" (func $write_i64 (param i64)))\n";
    sb += "  (import \"env\" \"write_f64\" (func $write_f64 (param f64)))\n";
    sb += "  (import \"env\" \"write_f32\" (func $write_f32 (param f32)))\n";
    sb += "  (import \"env\" \"write_bool\" (func $write_bool (param i32)))\n";
    sb += "  (import \"env\" \"write_str\" (func $write_str (param i32)))\n";
    if (usesTraceSink) sb += "  (import \"env\" \"trace_stderr\" (func $trace_stderr (param i32 i32)))\n";
    if (mainWithArguments) {
        sb += "  (import \"env\" \"arg_count\" (func $arg_count (result i32)))\n";
        sb += "  (import \"env\" \"arg_size\" (func $arg_size (param i32) (result i32)))\n";
        sb += "  (import \"env\" \"arg_read\" (func $arg_read (param i32) (param i32)))\n";
    }
    for (const std::string& name : neededExterns) {
        const IrTopLevelExtern& extern_ = **externs.get(name);
        // A `bridge func` that names a float operation WebAssembly has natively
        // is defined here rather than imported: the compiler supplies these
        // itself, so a program using `std` needs nothing from the host.
        if (wasmFloatOpFor(extern_) || bitOpOf(extern_)) continue;
        if (std::optional<RoundedMath::Function> rounded = wasmRoundedMathFor(extern_)) {
            if (std::find(roundedMathUsed.begin(), roundedMathUsed.end(), *rounded) == roundedMathUsed.end()) {
                roundedMathUsed.push_back(*rounded);
            }
            continue;
        }
        std::string params;
        for (const IrParam& p : extern_.params) params += cat({" (param ", wasmType(p.second), ")"});
        std::string result = hasFunctionResult(extern_.returnType) ? cat({" (result ", wasmType(extern_.returnType), ")"}) : "";
        sb += cat({"  (import \"env\" \"", name, "\" (func $", name, params, result, "))\n"});
    }
    for (const std::string& name : neededExterns) {
        const IrTopLevelExtern& extern_ = **externs.get(name);
        std::optional<RoundedMath::Function> rounded = wasmRoundedMathFor(extern_);
        if (rounded) {
            std::string ps;
            std::string args;
            for (size_t i = 0; i < extern_.params.size(); i++) {
                ps += " (param $a" + str((long long)i) + " f64)";
                if (i > 0) args += " ";
                args += "(local.get $a" + str((long long)i) + ")";
            }
            sb += "  (func $" + name + ps + " (result f64)\n";
            sb += cat({"    (call $rm.", RoundedMath::nameOf(*rounded), " ", args, ")\n"});
            sb += "  )\n";
            continue;
        }
        if (std::optional<BitOp> counted = bitOpOf(extern_)) {
            const char* instruction = *counted == BitOp::TrailingZeros ? "i64.ctz" : *counted == BitOp::LeadingZeros ? "i64.clz" : "i64.popcnt";
            sb += "  (func $" + name + " (param $a0 i64) (result i32)\n";
            sb += std::string("    (i32.wrap_i64 (") + instruction + " (local.get $a0)))\n";
            sb += "  )\n";
            continue;
        }
        std::optional<std::string> op = wasmFloatOpFor(extern_);
        if (!op) continue;
        std::string ps;
        for (size_t i = 0; i < extern_.params.size(); i++) ps += " (param $a" + str((long long)i) + " f64)";
        sb += "  (func $" + name + ps + " (result f64)\n";
        for (size_t i = 0; i < extern_.params.size(); i++) sb += "    (local.get $a" + str((long long)i) + ")\n";
        sb += "    (" + *op + ")\n";
        sb += "  )\n";
    }
    for (const auto& [_, closureType] : closureTypes) {
        const IrTypeFunction& callable = irCast<IrTypeFunction>(closureType.first);
        // The trailing parameter is the closure's environment address.
        std::vector<IrType> all = callable.params;
        all.insert(all.end(), callable.receivers.begin(), callable.receivers.end());
        all.push_back(closureEnvironment());
        std::string params;
        for (const IrType& t : all) params += cat({" (param ", wasmType(t), ")"});
        std::string result = hasFunctionResult(callable.ret) ? cat({" (result ", wasmType(callable.ret), ")"}) : "";
        sb += cat({"  (type $", closureType.second, " (func", params, result, "))\n"});
    }
    // A module can call through a callable parameter without creating a
    // lambda itself; `call_indirect` still needs a table to name.
    if (live) {
        sb += dispatch;
        sb += "  (table (export \"__live_table\") " + str(live->tableSize + (int32_t)closureFunctions.size()) + " funcref)\n";
        if (slots) sb += "  (elem (i32.const 0)" + bodies + ")\n";
    } else if (!closureTypes.empty()) sb += "  (table " + str((long long)closureFunctions.size()) + " funcref)\n";
    if (!closureFunctions.empty()) {
        std::string elements = "  (elem (i32.const " + str(closureFunctions.front().index) + ") ";
        for (size_t i = 0; i < closureFunctions.size(); i++) {
            if (i > 0) elements += " ";
            elements += "$__closure_" + str(closureFunctions[i].index);
        }
        elements += ")\n";
        sb += elements + "\n";
    }

    // The correctly rounded routines' tables sit after the string constants,
    // below the heap.
    RoundedMath::WasmRuntime roundedMath;
    if (!roundedMathUsed.empty()) {
        // The runtime's read-only tables are shared by all generations.
        int32_t address = patch ? live->mathAddress : alignTo(constCursor, 8);
        roundedMath = RoundedMath::wasmRuntime(roundedMathUsed, address);
        if (live) {
            live->mathAddress = address;
            live->layout.push_back(roundedMath.data);
        }
        if (patch) roundedMath.data.clear();
        else constCursor = address + roundedMath.size;
    }
    int32_t heap = alignTo(constCursor, 8);
    int32_t pages = 16;
    if (live) {
        // Leave at least one Wasm page for new literals before the free
        // lists. Exhausting it requires a fresh instance, never a heap move.
        constexpr int32_t page = 65536;
        if (!patch) live->heapBase = alignTo(heap + page, page);
        heap = live->heapBase;
        pages = std::max(pages, heap / page + 1);
        if (!patch) live->initialEnd = constCursor;
        live->literals = stringConsts;
        live->tableSize += (int32_t)closureFunctions.size();
        for (const auto& [key, _] : elementKinds) live->layout.push_back(key);
    }
    sb += "  (memory (export \"memory\") " + str(pages) + ")\n";
    sb += wasmHeapGlobals(heap);
    for (const auto& [name, type] : globalTypes) {
        sb += cat({"  (global $", name, " (mut ", wasmType(type), ") ", wasmZero(type), ")\n"});
    }
    for (const IrTopLevel& item : program.items) {
        const IrTopLevelGlobal* global = as<IrTopLevelGlobal>(item);
        if (global == nullptr || !global->exportName) continue;
        std::string internalName;
        if (const IrStmtVarDecl* s = as<IrStmtVarDecl>(global->stmt)) {
            internalName = s->name;
        } else if (const IrStmtFinDecl* s = as<IrStmtFinDecl>(global->stmt)) {
            internalName = s->name;
        } else if (const IrStmtLetDecl* s = as<IrStmtLetDecl>(global->stmt)) {
            internalName = s->name;
        } else {
            continue;
        }
        std::string escaped = replaceAll(replaceAll(*global->exportName, "\\", "\\\\"), "\"", "\\\"");
        sb += "  (export \"" + escaped + "\" (global $" + internalName + "))\n";
    }
    if (usesErrorSlot) {
        // `T ?! E` keeps its success type, so a raised error travels beside
        // the return value: a flag saying one is pending, and the error itself
        // erased to eight bytes. The flag is separate so that no error value,
        // zero included, can be mistaken for the absence of one.
        sb += "  (global $__azora_failed (mut i32) (i32.const 0))\n";
        sb += "  (global $__azora_err (mut i64) (i64.const 0))\n";
    }
    sb += injectedFunctions;
    for (const auto& [name, type] : lentGlobals) {
        sb += cat({"  (global $", name, " (mut ", wasmType(type), ") ", wasmZero(type), ")\n"});
    }
    if (usesAlloc) sb += wasmAllocatorRuntime() + renderElementsDispatch();
    if (growsArrays) sb += wasmArrayGrowth();
    if (usesDeferList) sb += wasmDeferRuntime();
    if (usesConcat) sb += rtConcat();
    if (usesOwnForeign) sb += rtOwnForeign();
    if (usesTextKeep) sb += rtTextKeep();
    if (usesDescribedSlots) sb += renderDescribedSlots();
    if (usesIsCheck) usesStrEq = true;
    if (usesStrEq) sb += rtStrEq();
    if (usesNullableStrEq) sb += rtNullableStrEq();
    if (usesStrCmp) sb += rtStrCmp();
    if (usesStrHash) sb += rtStrHash();
    if (usesRepeat) sb += rtRepeat();
    if (usesFmod) sb += rtFmod();
    if (usesWide) sb += rtWide();
    if (usesOptionalCell) sb += rtOptionalCell();
    if (usesWideOptionalCell) sb += rtWideOptionalCell();
    if (usesIntToStr) sb += rtIntToStr();
    if (usesLongToStr) sb += rtLongToStr();
    sb += roundedMath.functions;
    if (usesIsCheck) sb += rtIsCheck();
    if (usesUtf8) sb += WasmUtf8Runtime::core();
    sb += wasmStringIntrinsics();
    sb += globalInitText;
    sb += funcText;
    if (!globals.empty() && !patch) {
        sb += live ? "  (export \"__live_init\" (func $__init_globals))\n" : "  (start $__init_globals)\n";
    }
    for (const auto& [literal, offset] : stringConsts) {
        // Replaying the immutable suffix also covers an earlier patch
        // rejected by the host. A literal always has the same address.
        if (patch && offset < live->initialEnd) continue;
        sb += cat({"  (data (i32.const ", str(offset), ") \"", dataBytes(literal), "\")\n"});
    }
    if (live) live->cursor = constCursor;
    sb += roundedMath.data;
    for (const IrFunction* f : funcs) {
        std::string function = f == mainWithArguments ? "__main_entry" : f->name;
        sb += "  (export \"" + f->name + "\" (func $" + function + "))\n";
    }
    sb += ")\n";
    return trimEnd(sb);
}

std::string WasmCodegen::emitGlobalInitializer(const std::vector<IrStmt>& globals) {
    if (globals.empty()) return "";
    locals.clear();
    localIrTypes.clear();
    boxedLocals.clear();
    reservedLocals.clear();
    collectDeclaredNames(globals, reservedLocals);
    wideOwners.clear();
    tempCounter = 0;
    blockCounter = 0;
    loopStack.clear();
    labelTargets.clear();
    params.clear();
    errorHandlers.clear();
    currentIsFailable = false;
    deferPlan = Deferred::Plan{};

    out.clear();
    indent = 2;
    for (const IrStmt& stmt : globals) {
        if (const IrStmtVarDecl* s = as<IrStmtVarDecl>(stmt)) {
            line(cat({"(global.set $", s->name, " ", copyWide(emitAs(s->initializer, s->type), s->type), ")"}));
        } else if (const IrStmtFinDecl* s = as<IrStmtFinDecl>(stmt)) {
            line(cat({"(global.set $", s->name, " ", copyWide(emitAs(s->initializer, s->type), s->type), ")"}));
        } else if (const IrStmtLetDecl* s = as<IrStmtLetDecl>(stmt)) {
            line(cat({"(global.set $", s->name, " ", copyWide(emitAs(s->initializer, s->type), s->type), ")"}));
        } else {
            emitStmt(stmt);
        }
    }
    std::string body = finishBody(IrTypes::unit());
    std::string text = "  (func $__init_globals\n";
    for (const auto& [name, type] : locals) text += "    (local $" + name + " " + type + ")\n";
    text += body;
    text += "  )\n";
    return text;
}

// Branch every return (including a propagated failure) through one epilogue.
// The block leaves the result on the stack while its temporary cells are freed.
std::string WasmCodegen::finishBody(const IrType& result) {
    if (wideOwners.empty()) return out;
    std::string body = "    (block $__wide_exit";
    if (hasFunctionResult(result)) body += " (result " + wasmType(result) + ")";
    body += "\n" + replaceAll(out, "(return", "(br $__wide_exit") + "    )\n";
    for (const std::string& owner : wideOwners) {
        body += "    (call $__free (i32.wrap_i64 " + heldBits("(local.get " + owner + ")") + "))\n";
    }
    wideOwners.clear();
    return body;
}

std::string WasmCodegen::emitFunction(const IrFunction& func) {
    locals.clear();
    localIrTypes.clear();
    boxedLocals.clear();
    wideOwners.clear();
    tempCounter = 0;
    blockCounter = 0;
    loopStack.clear();
    labelTargets.clear();
    reservedLocals.clear();
    collectDeclaredNames(func.body, reservedLocals);
    params.clear();
    for (const IrParam& p : func.params) params.add(p.first);
    activeReactiveEffects.clear();
    emittingReactiveEffect = false;
    lazyLocals.clear();
    reactiveAliases.clear();
    currentFunctionName = func.name;
    currentReturnType = func.returnType;
    currentIsFailable = func.isFailable;
    errorHandlers.clear();
    for (const IrParam& p : func.params) localIrTypes.set(p.first, p.second);
    prepareDefers(func.body);
    lentParameters.clear();
    for (int32_t i : func.placeParams) lentParameters.emplace_back((size_t)i, func.params[(size_t)i]);

    out.clear();
    indent = 2;
    gatherBorrowed(func.body);
    for (const IrParam& p : func.params) boxParameter(p);
    for (const IrStmt& stmt : func.body) emitStmt(stmt);
    if (!endsWithTerminator(func.body)) {
        std::string deferred = exitCode(false);
        if (!deferred.empty()) line(deferred);
    }
    // A function that returns from inside a `when`/`if` - every arm of a
    // `when self { … }` ending in `return` - leaves nothing on the stack
    // where Wasm expects the result of an implicit return. `unreachable`
    // types as bottom, so it satisfies any result type, and it is the
    // truth: control never arrives here. Without it such a body is rejected
    // by the validator ("type mismatch in implicit return").
    if (!irIs<IrTypeUnit>(func.returnType) && !endsWithTerminator(func.body)) {
        indent = 2;
        line("unreachable");
    }
    std::string body = finishBody(currentReturnType);

    std::string sig = "  (func $";
    if (live && func.name != "main") sig += "__live_body.";
    sig += func.name;
    for (const IrParam& p : func.params) sig += cat({" (param $", p.first, " ", wasmType(p.second), ")"});
    if (hasFunctionResult(func.returnType)) sig += cat({" (result ", wasmType(func.returnType), ")"});
    sig += "\n";
    for (const auto& [n, t] : locals) {
        if (!params.contains(n)) sig += "    (local $" + n + " " + t + ")\n";
    }
    sig += body;
    sig += "  )\n";
    return sig;
}

/**
 * The entry point exported as `main` when the program's [main] takes
 * `...args`: the host holds the arguments, as a C runtime holds argv, and
 * hands each over as UTF-8 bytes (`arg_count`, then `arg_size` and `arg_read`
 * for each), which become the `Array<String>` the program's `main` is called
 * with.
 */
std::string WasmCodegen::emitMainEntry(const IrFunction& main) {
    const IrTypeArray* array = main.params.size() == 1 ? irAs<IrTypeArray>(main.params[0].second) : nullptr;
    if (!array || !irIs<IrTypeString>(array->element)) {
        fail("wasm gives main its arguments only as an Array<String>, not " + toString(main.params[0].second));
    }
    usesAlloc = true;
    std::string call = "(call $main (call $__main_arguments))";
    if (hasFunctionResult(main.returnType)) call = "(drop " + call + ")";
    return R"WAT(  (func $__main_arguments (result i32)
    (local $count i32) (local $array i32) (local $index i32) (local $size i32) (local $text i32)
    (local.set $count (call $arg_count))
    (local.set $array (call $__alloc (i32.add (i32.const 4) (i32.mul (local.get $count) (i32.const 4)))))
    (i32.store (local.get $array) (local.get $count))
    (local.set $index (i32.const 0))
    (block $done (loop $next
      (br_if $done (i32.ge_u (local.get $index) (local.get $count)))
      (local.set $size (call $arg_size (local.get $index)))
      (local.set $text (call $__alloc (i32.add (i32.const 4) (local.get $size))))
      (i32.store (local.get $text) (local.get $size))
      (call $arg_read (local.get $index) (i32.add (local.get $text) (i32.const 4)))
      (i32.store (i32.add (local.get $array) (i32.add (i32.const 4) (i32.mul (local.get $index) (i32.const 4)))) (local.get $text))
      (local.set $index (i32.add (local.get $index) (i32.const 1)))
      (br $next)))
    (local.get $array))
  (func $__main_entry
    )WAT" + call + ")\n";
}

/**
 * True when [body] ends in an instruction the Wasm validator accepts as the
 * producer of a value-returning function's result.
 *
 * Only a literal `return` (or a trap) qualifies. A `when` or `if` whose arms
 * all return is *semantically* terminal but lowers to `(if …)` blocks that
 * type as `[]`, so as far as the validator is concerned control still falls
 * off the end, which is a "type mismatch in implicit return". Those cases
 * want the terminator.
 */
// static
bool WasmCodegen::endsWithTerminator(const std::vector<IrStmt>& body) {
    if (body.empty()) return false;
    IrStmtKind kind = body.back().kind();
    return kind == IrStmtKind::Return || kind == IrStmtKind::Throw;
}

}  // namespace azora
