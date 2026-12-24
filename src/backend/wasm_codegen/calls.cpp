// WasmCodegen: calls - builtins, indirect calls through closures, printing,
// `??`, `inject`, raw pointers, ownership transfer and `purge`, and the
// generated deep copies (`clone`) and drops.
#include "backend/wasm_codegen.h"

#include "base/chars.h"
#include "base/failure.h"
#include "base/text.h"
#include "ir/mangling.h"
#include "ir/ownership_cleanup.h"
#include "ir/text_cleanup.h"

namespace azora {

namespace {

/** The string bridges the target implements over its UTF-8 runtime, in lookup order. */
constexpr const char* STRING_INTRINSICS[] = {
    "stringLength", "charAt", "ord", "chr", "isDigit", "isAlpha", "substring",
    "startsWith", "endsWith", "contains", "indexOf", "toChars", "fromChars",
};

/** The one argument of a call that takes exactly one. */
const IrExpr& single(const std::vector<IrExpr>& args) {
    if (args.empty()) failWith(FailureKind::NoSuchElement, "List is empty.");
    if (args.size() > 1) failWith(FailureKind::IllegalArgument, "List has more than one element.");
    return args[0];
}

/** Argument [index] of a call destructured into its first arguments. */
const IrExpr& component(const std::vector<IrExpr>& args, size_t index) {
    if (index >= args.size()) {
        failWith(FailureKind::IndexOutOfBounds, "Index " + str((long long)index) + " out of bounds for length " +
                                                    str((long long)args.size()));
    }
    return args[index];
}

/** The slot of field [name] in [layout]; fails as a missing map key does. */
const WasmCodegen::FieldSlot& slotNamed(const WasmCodegen::PackLayout& layout, const std::string& name) {
    const WasmCodegen::FieldSlot* slot = layout.fields.get(name);
    if (slot == nullptr) failWith(FailureKind::NoSuchElement, "Key " + name + " is missing in the map.");
    return *slot;
}

/** [value] with each character that is not a letter, digit or `_` written as `_`. */
std::string symbolSafe(const std::string& value) {
    std::u16string text = units(value);
    for (char16_t& c : text) {
        if (!(isLetterOrDigit(c) || c == u'_')) c = u'_';
    }
    return encodeUtf8(text);
}

}  // namespace

/** Whether [symbol] is imported from outside (`bridge .WebAssembly`), whatever it is named. */
bool WasmCodegen::isForeign(const std::string& symbol) {
    const IrTopLevelExtern* const* extern_ = externs.get(symbol);
    return extern_ != nullptr && (*extern_)->foreign;
}

/** True when a call to [name] is the compiler's builtin [local]. */
bool WasmCodegen::callDenotesBuiltin(const std::string& name, const std::string& local) {
    return !programFunctions.count(name) && !isForeign(name) && symbolDenotes(name, local);
}

std::string WasmCodegen::emitCall(const IrExprCall& expr) { return emitCall(expr, false); }

/**
 * [cellResult]: the call hands back a 16-byte value in a cell the caller now
 * owns (the ownership pass's `__cellResult`); it is read out of the cell, and
 * the cell and every lent cell that is not it are freed.
 */
std::string WasmCodegen::emitCall(const IrExprCall& expr, bool cellResult) {
    if (expr.name == TextCleanup::LENT_TEXT) {
        const IrExpr& text = single(expr.args);
        std::string t = newTemp("i32");
        std::string value = "(local.tee " + t + " " + emitExpr(text) + ")";
        lentTexts.push_back(freeText("(local.get " + t + ")", !TextCleanup::buildsText(text)));
        return value;
    }
    size_t mark = lentTexts.size();
    std::string value = emitCallValue(expr, cellResult);
    return freeLentTexts(value, expr.type, mark);
}

/** The instruction that frees [text], which stays when it [mayBeConstant] and is. */
std::string WasmCodegen::freeText(const std::string& text, bool mayBeConstant) {
    usesAlloc = true;
    if (mayBeConstant) usesTextFree = true;
    return (mayBeConstant ? "(call $__free_text " : "(call $__free ") + text + ")";
}

std::string WasmCodegen::freeText(const TextPiece& piece) { return freeText(piece.built, piece.mayBeConstant); }

/** The frees of the texts lent since there were [mark] of them. */
std::vector<std::string> WasmCodegen::takeLentTexts(size_t mark) {
    std::vector<std::string> frees(lentTexts.begin() + (std::ptrdiff_t)mark, lentTexts.end());
    lentTexts.resize(mark);
    return frees;
}

/** [value], of [type], with each text lent to compute it since there were [mark] of them freed after it. */
std::string WasmCodegen::freeLentTexts(const std::string& value, const IrType& type, size_t mark) {
    return lentTexts.size() == mark ? value : freeLent(value, type, takeLentTexts(mark));
}

std::string WasmCodegen::emitCallValue(const IrExprCall& expr, bool cellResult) {
    if (Intrinsics::isSimd(expr.name)) return emitVectorCall(expr);
    if (expr.name == Intrinsics::BIT_CAST) return emitBitCast(expr);
    for (const char* atomic : {"_atomicLoad", "_atomicStore", "_atomicAdd", "_atomicCas"}) {
        if (callDenotesBuiltin(expr.name, atomic)) {
            fail("WebAssembly synchronization requires shared memory and atomic instructions, which this target does not "
                 "support yet");
        }
    }
    if (expr.name == Intrinsics::NULL_COALESCE) return emitNullCoalesce(expr);
    if (expr.name == "__delay") fail("WebAssembly delay requires a host clock, which this target does not support yet");
    // A call argument the LLVM target frees after the call. This target frees
    // only a value's cell (isLentCell) and a tuple (isLentTuple) so far;
    // anything else is the value itself. `a?.b` reaches only the interpreter so far; a call to a
    // symbol that does not exist would fail later, in the assembler, without
    // a name.
    if (expr.name == "__safeMember") fail("WebAssembly cannot lower '?.' (safe member access) yet");
    if (expr.name == "__temporary" || expr.name == "__temporaryUnlessReturned") return emitExpr(single(expr.args));
    if (expr.name == "__cellResult") {
        const IrExprCall* inner = as<IrExprCall>(single(expr.args));
        if (inner == nullptr) fail("'__cellResult' wraps a call");
        // A `Quad` is a `Double` here, eight bytes in the slot itself: no cell.
        return emitCall(*inner, crossesInCell(expr.type));
    }
    // `__witness_drop` giving up the heap cell a 16-byte value (the call's
    // type) crossed an erased slot in; a null slot holds none. A `Quad` here
    // is a `Double`, in the slot itself.
    if (expr.name == "__dropCell") {
        const IrExpr& slot = single(expr.args);
        std::string value = emitExpr(slot);
        if (!crossesInCell(expr.type)) return "(block (result i32) (drop " + value + ") (i32.const 0))";
        std::string bits = isFlagged(typeOf(slot)) ? heldBits(value) : value;
        usesAlloc = true;
        return "(block (result i32) (call $__free (i32.wrap_i64 " + bits + ")) (i32.const 0))";
    }
    // An array here keeps every element in a slot, and what the slots hold is not given back.
    if (expr.name == "__elementBytes") return "(i32.const 0)";
    if (expr.name == "__panic") {
        // The message is evaluated even though the target has no host panic
        // reporter. `unreachable` is Wasm's bottom instruction.
        return "(block (result i32) (drop " + emitExpr(single(expr.args)) + ") unreachable)";
    }
    // The compiler-supplied `clone` (and a `Copy` aggregate's copy): a deep
    // copy generated once per type (renderIsolatedCopy).
    if (expr.name == "__isolated") {
        const IrExpr& value = single(expr.args);
        // A scalar is its own copy (a clone reached through a descriptor asks
        // every described type, numbers included), and so is a vector's v128
        // and an optional's.
        IrType type = typeOf(value);
        if (IrTypes::optionalInCell(type) || irIs<IrTypeInteger>(type) || IrTypes::isFloat(type) || irIs<IrTypeBool>(type) || irIs<IrTypeChar>(type) ||
            irIs<IrTypeVector>(type)) {
            return emitExpr(value);
        }
        if (!copiesInIsolation(type)) fail("WebAssembly cannot copy a " + toString(type) + " for 'clone' yet");
        usesAlloc = true;
        std::string copy = isolatedCopyName(type);
        return "(call $" + copy + " " + emitExpr(value) + ")";
    }
    // An array's own block, whose slots hold what the first's do.
    if (expr.name == "__blockCopy") {
        const IrExpr& array = single(expr.args);
        usesAlloc = true;
        std::string name = "__azora_clone_" + str((long long)isolatedCopies.size());
        std::string copy = isolatedCopies.getOrPut(BLOCK_ONLY + shown(typeOf(array)), {name, typeOf(array)}).first;
        return "(call $" + copy + " " + emitExpr(array) + ")";
    }
    if (expr.name == "__alloc") return emitPointerAlloc(expr);
    if (expr.name == "__allocBuffer") return emitPointerBufferAlloc(expr);
    if (expr.name == "__deref") {
        const IrExpr& pointer = single(expr.args);
        const IrTypePointer* pointerType = irAs<IrTypePointer>(typeOf(pointer));
        IrType pointee = pointerType ? pointerType->inner : expr.type;
        return coerceWasm(cat({"(", wasmLoad(pointee), " ", emitExpr(pointer), ")"}), pointee, expr.type);
    }
    if (expr.name == "__derefAssign") {
        const IrExpr& pointer = component(expr.args, 0);
        const IrExpr& value = component(expr.args, 1);
        const IrTypePointer* pointerType = irAs<IrTypePointer>(typeOf(pointer));
        IrType pointee = pointerType ? pointerType->inner : typeOf(value);
        std::string stored = coerceWasm(emitExpr(value), typeOf(value), pointee);
        return wrapCallResult(expr.type, cat({"(", wasmStore(pointee), " ", emitExpr(pointer), " ", stored, ")"}));
    }
    if (expr.name == "__take" || expr.name == "__lift") return emitOwnershipTake(single(expr.args));
    if (expr.name == TextCleanup::FREE_TEXT) {
        const IrExpr& text = single(expr.args);
        return wrapCallResult(expr.type, freeText(emitExpr(text), !TextCleanup::buildsText(text)));
    }
    if (expr.name == TextCleanup::COPY_TEXT) {
        usesAlloc = true;
        usesTextCopy = true;
        return "(call $__text_copy " + emitExpr(single(expr.args)) + ")";
    }
    if (expr.name == "__replace") return wrapCallResult(expr.type, emitReplace(expr));
    if (expr.name == "__held") {
        // Kept in the statement's own local; one of an earlier turn of a loop goes first.
        const IrExprVar& place = cast<IrExprVar>(expr.args[0]);
        IrType type = typeOf(expr.args[1]);
        std::string value = newTemp(wasmType(type));
        std::string read = "(local.get " + value + ")";
        return cat({"(block (result ", wasmType(type), ") (local.set ", value, " ", emitExpr(expr.args[1]), ") ", emitPurge(expr.args[0]), " ",
                    storeVariable(place.name, place.type, coerceWasm(read, type, place.type)), " ", read, ")"});
    }
    if (expr.name == "__purge") return wrapCallResult(expr.type, emitPurge(single(expr.args)));
    if (expr.receiver) {
        IrType receiverType = typeOf(expr.receiver);
        if (!irIs<IrTypeFunction>(receiverType)) fail("indirect call receiver is not a callable type");
        const IrTypeFunction& callable = irCast<IrTypeFunction>(receiverType);
        std::string closure = newTemp("i32");
        std::string typeName = closureTypeName(receiverType);
        std::vector<IrType> declared = callable.params;
        declared.insert(declared.end(), callable.receivers.begin(), callable.receivers.end());
        std::string args;
        std::vector<std::string> lent;
        std::vector<LentPlace> places;
        for (size_t i = 0; i < expr.args.size(); i++) {
            IrType from = typeOf(expr.args[i]);
            std::string value;
            if (handsBack(callable, (int32_t)i)) {
                value = coerceWasm(emitLent(expr.args[i], i, declared[i], places), from, declared[i]);
            } else if (i < declared.size()) {
                bool viewed = seenThroughView(from, declared[i]) || viewedInBranches(expr.args[i], declared[i]);
                value = emitArgumentOf(expr.args[i], declared[i], viewed && specViews.closuresLookOnly((int32_t)i), lent);
            } else {
                value = emitExpr(expr.args[i]);
            }
            if (i > 0) args += " ";
            args += value;
        }
        std::string environment = "(i32.load (i32.add (local.get " + closure + ") (i32.const 4)))";
        std::string tableIndex = "(i32.load (local.get " + closure + "))";
        std::string operands;
        for (const std::string* part : {&args, &environment, &tableIndex}) {
            if (part->empty()) continue;
            if (!operands.empty()) operands += " ";
            operands += *part;
        }
        std::string result = hasFunctionResult(callable.ret) ? cat({" (result ", wasmType(callable.ret), ")"}) : "";
        std::string call = cat({"(block", result, " ", "(local.set ", closure, " ", emitExpr(expr.receiver), ") ",
                                "(call_indirect (type $", typeName, ") ", operands, "))"});
        call = takeBack(call, callable.ret, places);
        return freeLent(wrapCallResult(expr.type, callResult(call, callable.ret, expr.type)), expr.type, lent);
    }
    // `toString(x)` renders as interpolation does; an erased value carries no type to render it by.
    if (callDenotesBuiltin(expr.name, "toString") && expr.args.size() == 1) {
        const IrExpr& value = single(expr.args);
        if (irIs<IrTypeAny>(typeOf(value))) fail("wasm cannot convert an erased value to a String yet");
        return stringify(value);
    }
    if ((callDenotesBuiltin(expr.name, "println") || callDenotesBuiltin(expr.name, "print")) && expr.args.size() == 1) {
        const IrExpr& arg = single(expr.args);
        std::string operation = callDenotesBuiltin(expr.name, "print") ? "write" : "print";
        IrType argType = typeOf(arg);
        // A template or concatenation printed here is built for the print alone.
        if (irIs<IrTypeString>(argType)) return wrapCallResult(expr.type, printText(operation, textOf(arg)));
        if (!irIs<IrTypeNullable>(argType)) return wrapCallResult(expr.type, printValue(operation, emitExpr(arg), argType));
        // A nullable prints what it holds, or `null`.
        OpenNullable opened = openNullable(emitExpr(arg), argType);
        IrType inner = nullableInner(irCast<IrTypeNullable>(argType));
        std::string absent = "(call $" + operation + "_str (i32.const " + str(internString("null")) + "))";
        return wrapCallResult(expr.type, cat({"(block ", opened.set, " (if ", opened.present, " (then ",
                                              printValue(operation, opened.held, inner), ") (else ", absent, ")))"}));
    }
    if (expr.name == "__isCheck") {
        if (isSpecValue(typeOf(component(expr.args, 0)))) return specIsCheck(expr);
        usesIsCheck = true;
    }
    if (expr.name == "__inject") return emitInject(expr);
    // `Array::fill<T>(count)` → `[ len, T×count ]`, each slot as wide as an
    // array literal's (a `Double` takes eight bytes); `__alloc` zeroes it.
    if (callDenotesBuiltin(expr.name, "Array_fill")) {
        usesAlloc = true;
        std::string t = newTemp("i32");
        std::string count = emitExpr(component(expr.args, 0));
        const IrTypeArray* array = irAs<IrTypeArray>(expr.type);
        int32_t stride = wasmSize(array ? array->element : IrTypes::any());
        return "(block (result i32)\n  (local.set " + t + " (call $__alloc (i32.add (i32.const 4) (i32.mul " + count + " (i32.const " +
               str(stride) + ")))))\n  (i32.store (local.get " + t + ") " + count + ")\n  (local.get " + t + "))";
    }
    const char* intrinsic = nullptr;
    for (const char* candidate : STRING_INTRINSICS) {
        if (callDenotesBuiltin(expr.name, candidate)) {
            intrinsic = candidate;
            break;
        }
    }
    if (intrinsic != nullptr) {
        neededIntrinsics.getOrPut(intrinsic, {}).add(expr.name);
        useUtf8();
    }
    if (externs.contains(expr.name) && intrinsic == nullptr) neededExterns.add(expr.name);
    // Arguments take the callee's declared parameter types and the result
    // leaves its physical return type: a generic callee's are erased.
    auto declaredEntry = functionParams.find(expr.name);
    const std::vector<IrType>* declared = declaredEntry == functionParams.end() ? nullptr : &declaredEntry->second;
    auto result = functionResults.find(expr.name);
    IrType physical = result != functionResults.end() ? result->second : expr.type;
    // The value of a `T?` result that holds a 16-byte one is that cell itself; any other result is read out of its cell.
    const IrTypeNullable* optional = irIs<IrTypeNullable>(physical) ? irAs<IrTypeNullable>(expr.type) : nullptr;
    bool readOut = crossesInCell(expr.type) && !(optional && !IrTypes::optionalInCell(optional->inner));
    std::vector<std::string> lentCells;
    std::vector<std::string> lent;
    size_t texts = lentTexts.size();
    std::vector<LentPlace> places;
    auto exclusive = placeParams.find(expr.name);
    std::string args;
    for (size_t i = 0; i < expr.args.size(); i++) {
        const IrExpr& arg = expr.args[i];
        const IrType* param = declared != nullptr && i < declared->size() ? &(*declared)[i] : nullptr;
        // A pack seen through a spec at an erased parameter is that spec's argument, then erased.
        const IrExprNumCast* view = param ? viewAtErased(arg, *param) : nullptr;
        // An `if` choosing among packs makes the view of the one it chooses.
        bool branchViews = param && !view && viewedInBranches(arg, *param) && specViews.looksOnly(expr.name, (int32_t)i);
        bool written = param && exclusive != placeParams.end() && exclusive->second.contains((int32_t)i);
        std::string emitted = branchViews ? emitArgumentOf(arg, *param, true, lent)
                              : written   ? emitLent(arg, i, *param, places)
                                          : emitExpr(view ? view->value : arg);
        if (isLentCell(arg, readOut)) {
            // An erased optional holds the cell's address beside its flag: none when it is absent.
            bool beside = isFlagged(typeOf(arg));
            std::string cell = newTemp(beside ? "v128" : "i64");
            std::string slot = "(local.get " + cell + ")";
            lentCells.push_back(beside ? heldBits(slot) : slot);
            emitted = "(local.tee " + cell + " " + emitted + ")";
        } else if (isLentTuple(arg)) {
            std::string tuple = newTemp("i32");
            lent.push_back("(call $" + ownershipDropName(typeOf(arg)) + " (local.get " + tuple + "))");
            emitted = "(local.tee " + tuple + " " + emitted + ")";
        }
        if (param && !branchViews) {
            emitted = asArgument(expr.name, (int32_t)i, [&] {
                bool looksOnly = specViews.looksOnly(expr.name, (int32_t)i);
                if (!view) return emitArgument(emitted, typeOf(arg), *param, looksOnly, lent);
                return coerceWasm(emitArgument(emitted, typeOf(view->value), view->type, looksOnly, lent), view->type, *param);
            });
        }
        if (i > 0) args += " ";
        args += emitted;
    }
    // Freed before a failure is passed on.
    for (std::string& freed : takeLentTexts(texts)) lent.push_back(std::move(freed));
    std::string called = "(call $" + expr.name + (args.empty() ? "" : " " + args) + ")";
    // A host import's `String` is copied into Azora's memory where the call
    // returns: the host wrote it wherever it chose, and Azora owns it from
    // here. A compiler-supplied float or math bridge is not an import.
    bool hostString = false;
    if (neededExterns.contains(expr.name) && result != functionResults.end() && irIs<IrTypeString>(result->second)) {
        if (const IrTopLevelExtern* const* extern_ = externs.get(expr.name)) {
            hostString = !wasmFloatOpFor(**extern_) && !wasmRoundedMathFor(**extern_);
        }
    }
    if (hostString) {
        usesAlloc = true;
        usesOwnForeign = true;
    }
    std::string call = hostString ? "(call $__str_own_foreign " + called + ")" : takeBack(called, physical, places);
    std::string value;
    if (cellResult && readOut) {
        usesAlloc = true;
        std::string returned = newTemp(wasmType(physical));
        std::string read = coerceWasm("(local.tee " + returned + " " + call + ")", physical, expr.type);
        std::string held = newTemp(wasmType(expr.type));
        std::string slot = "(local.get " + returned + ")";
        std::string address = isFlagged(physical) ? heldBits(slot) : slot;
        std::string frees = "(call $__free (i32.wrap_i64 " + address + "))";
        for (const std::string& cell : lentCells) {
            frees += " (if (i64.ne " + cell + " " + address + ") (then (call $__free (i32.wrap_i64 " + cell + "))))";
        }
        for (const std::string& freed : lent) frees += " " + freed;
        value = "(block (result " + wasmType(expr.type) + ") (local.set " + held + " " + read + ") " + frees + " (local.get " + held + "))";
    } else {
        for (const std::string& cell : lentCells) lent.push_back("(call $__free (i32.wrap_i64 " + cell + "))");
        value = freeLent(wrapCallResult(expr.type, callResult(call, physical, expr.type)), expr.type, lent);
    }
    return failableFunctions.count(expr.name) ? checkedCall(value, expr.type) : value;
}

/**
 * Whether [arg] is a cell this call site makes for a 16-byte value given to an
 * erased parameter, `T` or `T?` (a cast the ownership pass marked as lent), and
 * frees after the call. One the callee may hand back is freed only when the
 * call's result is [readOut] of it; a `T?` result may be that very cell.
 */
bool WasmCodegen::isLentCell(const IrExpr& arg, bool readOut) {
    const IrExprCall* call = as<IrExprCall>(arg);
    if (call == nullptr) return false;
    if (call->name != "__temporary" && !(call->name == "__temporaryUnlessReturned" && readOut)) return false;
    if (call->args.size() != 1) return false;
    const IrExprNumCast* cast = as<IrExprNumCast>(call->args[0]);
    if (cast == nullptr) return false;
    IrType given = typeOf(cast->value);
    if (irIs<IrTypeAny>(cast->type)) return crossesInCell(given);
    const IrTypeNullable* erased = irAs<IrTypeNullable>(cast->type);
    const IrTypeNullable* optional = irAs<IrTypeNullable>(given);
    return erased && irIs<IrTypeAny>(erased->inner) && crossesInCell(optional ? optional->inner : given);
}

/** Whether [arg] is a tuple made for this call alone: what the callee took out of it is no longer in it. */
bool WasmCodegen::isLentTuple(const IrExpr& arg) const {
    const IrExprCall* call = as<IrExprCall>(arg);
    return ownsTuples && call != nullptr && call->name == "__temporary" && irIs<IrTypeTuple>(typeOf(arg));
}

/** [value], a call's, with what frees each allocation it was [lent] run once it has been computed. */
std::string WasmCodegen::freeLent(const std::string& value, const IrType& type, const std::vector<std::string>& lent) {
    if (lent.empty()) return value;
    std::string scalar = hasFunctionResult(type) ? wasmType(type) : "i32";
    std::string result = newTemp(scalar);
    std::string frees;
    for (size_t i = 0; i < lent.size(); i++) {
        if (i > 0) frees += " ";
        frees += lent[i];
    }
    return "(block (result " + scalar + ") (local.set " + result + " " + value + ") " + frees + " (local.get " + result + "))";
}

/**
 * `inject T`: the program's one `T`, built by `__singleton_T` the first time
 * it is asked for and kept in a global for the rest of the program, as the
 * interpreter keeps it in its singleton table.
 */
std::string WasmCodegen::emitInject(const IrExprCall& expr) {
    const IrExprStringLiteral* literal = expr.args.size() == 1 ? as<IrExprStringLiteral>(expr.args[0]) : nullptr;
    if (literal == nullptr) fail("WebAssembly inject lowering requires a type name");
    const std::string& typeName = literal->value;
    std::string factory = "__singleton_" + removePrefix(typeName, "__");
    auto found = functionResults.find(factory);
    if (found == functionResults.end()) fail("no singleton factory for '" + typeName + "' - is it declared as `solo`?");
    IrType factoryType = found->second;
    std::string global = "__azora_singleton_" + symbolSafe(typeName);
    injectedSingletons.set(global, factoryType);
    std::string scalar = wasmType(factoryType);
    std::string read = "(global.get $" + global + ")";
    return "(block (result " + scalar + ") (if (" + scalar + ".eqz " + read + ") (then (global.set $" + global + " (call $" + factory +
           ")))) " + coerceWasm(read, factoryType, expr.type) + ")";
}

/**
 * `a ?? b` - what `a` holds, or `b` when it holds nothing. A nullable is held
 * as its inner type with null as all-zero bits, so the test is on the bits;
 * `a` is evaluated once and `b` only when it is null.
 */
std::string WasmCodegen::emitNullCoalesce(const IrExprCall& expr) {
    const IrExpr& left = component(expr.args, 0);
    const IrExpr& right = component(expr.args, 1);
    IrType leftType = typeOf(left);
    if (!irIs<IrTypeNullable>(leftType) && !irIs<IrTypeAny>(leftType)) return emitAs(left, expr.type);
    if (isFlagged(leftType)) {
        std::string held = newTemp("v128");
        std::string resultType = wasmType(expr.type);
        return cat({"(block (result ", resultType, ") (local.set ", held, " ", emitExpr(left), ") ", "(if (result ", resultType,
                    ") (i32.eqz ", presenceOf("(local.get " + held + ")"), ") ", "(then ", emitAs(right, expr.type), ") ", "(else ",
                    coerceWasm("(local.get " + held + ")", leftType, expr.type), ")))"});
    }
    std::string scalar = wasmType(leftType);
    std::string held = newTemp(scalar);
    std::string isNull;
    if (scalar == "f64") {
        isNull = "(i64.eqz (i64.reinterpret_f64 (local.get " + held + ")))";
    } else if (scalar == "f32") {
        isNull = "(i32.eqz (i32.reinterpret_f32 (local.get " + held + ")))";
    } else {
        isNull = "(" + scalar + ".eqz (local.get " + held + "))";
    }
    std::string resultType = wasmType(expr.type);
    return cat({"(block (result ", resultType, ") (local.set ", held, " ", emitExpr(left), ") ", "(if (result ", resultType, ") ",
                isNull, " ", "(then ", emitAs(right, expr.type), ") ", "(else ",
                coerceWasm("(local.get " + held + ")", leftType, expr.type), ")))"});
}

/** Prints [value], a value of [type], through the host's [operation] (`print` or `write`). */
std::string WasmCodegen::printValue(const std::string& operation, const std::string& value, const IrType& type) {
    // A real number is written by the core library's `_doubleText` / `_floatText`,
    // not the host: printing one and interpolating it write the same digits.
    // The host prints numbers signed; an unsigned one is rendered here, and a
    // `Char` is the text of its code point.
    if (wasmType(type) == "f64" || wasmType(type) == "f32" || isUnsignedNumber(type) || irIs<IrTypeChar>(type) || isWide(type)) {
        return printText(operation, textOfValue(value, type));
    }
    std::string fn;
    if (irIs<IrTypeString>(type)) {
        fn = operation + "_str";
    } else if (irIs<IrTypeBool>(type)) {
        fn = operation + "_bool";
    } else if (wasmType(type) == "i64") {
        fn = operation + "_i64";
    } else {
        fn = operation + "_i32";
    }
    return "(call $" + fn + " " + value + ")";
}

/** Prints [text] through the host's [operation] (`print` or `write`), then frees what was built for it. */
std::string WasmCodegen::printText(const std::string& operation, const TextPiece& text) {
    TextPiece held = heldText(text);
    std::string print = "(call $" + operation + "_str " + held.text + ")";
    if (held.built.empty()) return print;
    return "(block " + print + " " + freeText(held) + ")";
}

/**
 * Holds the nullable [value] in a temporary: the instruction that sets it, an
 * `i32` that is 1 when it holds something, and what it holds as its inner
 * type (meaningful only when present).
 */
WasmCodegen::OpenNullable WasmCodegen::openNullable(const std::string& value, const IrType& type) {
    std::string wasm = wasmType(type);
    std::string t = newTemp(wasm);
    std::string local = "(local.get " + t + ")";
    std::string set = "(local.set " + t + " " + value + ")";
    if (isFlagged(type)) return OpenNullable{set, presenceOf(local), unerase(heldBits(local), nullableInner(irCast<IrTypeNullable>(type)))};
    return OpenNullable{set, "(" + wasm + ".ne " + local + " (" + wasm + ".const 0))", local};
}

/** An unsigned integer (`UInt`, `ULong`, `UByte`, `UShort`, `USize`) - not a `Char`. */
bool WasmCodegen::isUnsignedNumber(const IrType& type) {
    return !irIs<IrTypeChar>(type) && isUnsigned(type) && wasmType(type) != "v128";
}

/** An unsigned [value] held in an i32, kept to its own width. */
// static
std::string WasmCodegen::unsignedBits(const std::string& value, const IrType& type) {
    const IrTypeInteger* integer = irAs<IrTypeInteger>(type);
    int32_t bits = integer ? integer->bits : 32;
    if (bits >= 32) return value;
    return "(i32.and " + value + " (i32.const " + str((long long)((int64_t{1} << bits) - 1)) + "))";
}

/** A call's result converted from the callee's [physical] return type to the call site's [expected] one. */
std::string WasmCodegen::callResult(const std::string& call, const IrType& physical, const IrType& expected) {
    if (hasFunctionResult(physical) && hasFunctionResult(expected)) return coerceWasm(call, physical, expected);
    return call;
}

/** Turns an erased Unit/Nothing call into a value-shaped Wasm expression. */
// static
std::string WasmCodegen::wrapCallResult(const IrType& type, const std::string& call) {
    if (irIs<IrTypeUnit>(type)) return "(block (result i32) " + call + " (i32.const 0))";
    if (irIs<IrTypeNothing>(type)) return "(block (result i32) " + call + " unreachable)";
    return call;
}

/**
 * `alloc value` - a fresh heap block owning the value. An array's elements
 * move into a buffer of their own rather than the pointer aliasing the array's
 * storage, so purging the pointer releases exactly that buffer.
 */
std::string WasmCodegen::emitPointerAlloc(const IrExprCall& expr) {
    usesAlloc = true;
    const IrExpr& valueExpr = single(expr.args);
    std::string value = emitExpr(valueExpr);
    std::string block = newTemp("i32");
    IrType valueType = typeOf(valueExpr);
    const IrTypePointer* pointerType = irAs<IrTypePointer>(expr.type);
    if (const IrTypeArray* array = irAs<IrTypeArray>(valueType)) {
        int32_t stride = wasmSize(array->element);
        if (pointerType != nullptr && wasmSize(pointerType->inner) != stride) {
            fail("alloc of " + toString(valueType) + " as " + toString(pointerType->inner) + " changes the element slot width");
        }
        std::string source = newTemp("i32");
        std::string s = str(stride);
        std::string items = "(i32.add (local.get " + source + ") (i32.const 4)) ";
        std::string bytes = "(i32.mul (i32.load (local.get " + source + ")) (i32.const " + s + "))";
        // The elements move: the array itself is still its owner's, with nothing to destroy but its block.
        bool owned = copiesInIsolation(array->element) || irIs<IrTypeAny>(array->element) || irIs<IrTypeNullable>(array->element);
        std::string emptied = owned ? "(memory.fill " + items + "(i32.const 0) " + bytes + ") " : "";
        return "(block (result i32) (local.set " + source + " " + value + ") " + "(local.set " + block +
               " (call $__alloc_buffer (i32.load (local.get " + source + ")) (i32.const " + s + "))) " + "(memory.copy (local.get " +
               block + ") " + items + bytes + ") " + emptied + "(local.get " + block + "))";
    }
    // The block holds the pointee type, which is erased behind a `T*`.
    IrType pointee = pointerType ? pointerType->inner : valueType;
    std::string slot = newTemp(wasmType(pointee));
    return cat({"(block (result i32) (local.set ", slot, " ", coerceWasm(value, valueType, pointee), ") ", "(local.set ", block,
                " (call $__alloc (i32.const ", str(wasmSize(pointee)), "))) ", "(", wasmStore(pointee), " (local.get ", block,
                ") (local.get ", slot, ")) ", "(local.get ", block, "))"});
}

/** `alloc .() * count` - `count` zeroed elements; a negative or oversized count traps. */
std::string WasmCodegen::emitPointerBufferAlloc(const IrExprCall& expr) {
    usesAlloc = true;
    const IrTypePointer* pointerType = irAs<IrTypePointer>(expr.type);
    if (pointerType == nullptr) fail("buffer allocation must produce a pointer, got " + toString(expr.type));
    IrType element = pointerType->inner;
    const IrExpr& countExpr = single(expr.args);
    IrType countType = typeOf(countExpr);
    std::string countWasm = wasmType(countType);
    std::string count;
    if (countWasm == "i32") {
        count = emitExpr(countExpr);
    } else if (countWasm == "i64") {
        std::string wide = newTemp("i64");
        count = "(block (result i32) (local.set " + wide + " " + emitExpr(countExpr) + ") " + "(if (i64.gt_u (local.get " + wide +
                ") (i64.const " + str(WASM_MAX_ALLOC) + ")) (then unreachable)) " + "(i32.wrap_i64 (local.get " + wide + ")))";
    } else {
        fail("buffer count must be an integer, got " + toString(countType));
    }
    return "(call $__alloc_buffer " + count + " (i32.const " + str(wasmSize(element)) + "))";
}

/**
 * `take place`: the place's value, leaving zero in its storage so nothing
 * else owns it.
 */
std::string WasmCodegen::emitOwnershipTake(const IrExpr& place) {
    IrType placeType = typeOf(place);
    std::string result = newTemp(wasmType(placeType));
    std::optional<std::string> address;
    if (const IrExprMember* member = as<IrExprMember>(place)) {
        address = fieldAddr(member->target, member->name);
    } else if (const IrExprIndex* index = as<IrExprIndex>(place)) {
        address = elemAddr(index->target, index->index);
    } else if (const IrExprTupleAccess* part = as<IrExprTupleAccess>(place)) {
        IrType targetType = typeOf(part->target);
        const IrTypeTuple* tuple = irAs<IrTypeTuple>(targetType);
        if (tuple == nullptr) return emitExpr(place);
        // A part held as its bits, or in a cell, is only read: the tuple goes on having it.
        const IrType& component = tuple->elements.at((size_t)part->index);
        if (!tupleMayOwn({component}) || heldInCell(component)) return emitExpr(place);
        std::string whole = newTemp("i32");
        std::string slot = "(i32.add (local.get " + whole + ") (i32.const " + str(tupleOffsets(tuple->elements).first.at((size_t)part->index)) + "))";
        return cat({"(block (result ", wasmType(placeType), ") (local.set ", whole, " ", emitExpr(part->target), ") (local.set ", result, " ",
                    emitTupleComponent("(local.get " + whole + ")", tuple->elements, part->index, placeType), ") (i64.store ", slot,
                    " (i64.const 0)) (local.get ", result, "))"});
    }
    if (address) {
        std::string slot = newTemp("i32");
        const IrExprMember* member = as<IrExprMember>(place);
        IrType stored = member ? fieldSlot(member->target, member->name).type : placeType;
        std::string zero = wasmZero(stored);
        return cat({"(block (result ", wasmType(placeType), ") (local.set ", slot, " ", *address, ") ", "(local.set ", result, " ",
                    coerceWasm(cat({"(", wasmLoad(stored), " (local.get ", slot, "))"}), stored, placeType), ") ", "(",
                    wasmStore(stored), " (local.get ", slot, ") ", zero, ") (local.get ", result, "))"});
    }
    const IrExprVar* var = as<IrExprVar>(place);
    if (var != nullptr && var->name != "__null") {
        if (const std::string* boxed = boxedLocals.get(var->name)) {
            return cat({"(block (result ", wasmType(placeType), ") ", "(local.set ", result, " (", wasmLoad(placeType), " (local.get $",
                        *boxed, "))) ", "(", wasmStore(placeType), " (local.get $", *boxed, ") ", wasmZero(placeType), ") (local.get ",
                        result, "))"});
        }
        std::string clear = globalTypes.contains(var->name) ? cat({"(global.set $", var->name, " ", wasmZero(placeType), ")"})
                                                            : cat({"(local.set $", var->name, " ", wasmZero(placeType), ")"});
        return cat({"(block (result ", wasmType(placeType), ") (local.set ", result, " ", emitExpr(place), ") ", clear,
                    " (local.get ", result, "))"});
    }
    return emitExpr(place);
}

/**
 * `purge pointer` returns the pointer's block to the allocator. It releases
 * storage only: elements are not destroyed, which is what a container that
 * has already moved them out relies on.
 */
std::string WasmCodegen::emitPurge(const IrExpr& value) {
    IrType valueType = typeOf(value);
    const IrTypeNullable* nullable = irAs<IrTypeNullable>(valueType);
    IrType type = nullable ? nullable->inner : valueType;
    usesAlloc = true;
    newTemp("i32");
    if (isOwnedBlock(type)) {
        std::string drop = ownershipDropName(type);
        return "(call $" + drop + " " + emitOwnershipTake(value) + ")";
    }
    const IrTypePointer* pointer = irAs<IrTypePointer>(type);
    if (pointer == nullptr) fail("purge of " + toString(type) + " is not supported by the WebAssembly target");
    const IrTypeNamed* pointee = irAs<IrTypeNamed>(pointer->inner);
    if (pointee && structs.count(pointee->name)) fail("owned pack pointee destruction is not supported by the WebAssembly target");
    return "(call $__free " + emitOwnershipTake(value) + ")";
}

/** A pack, an array or a closure: what `clone` copies rather than shares. */
bool WasmCodegen::copiesInIsolation(const IrType& type) {
    const IrTypeNamed* named = irAs<IrTypeNamed>(type);
    return irIs<IrTypeString>(type) || irIs<IrTypeFunction>(type) || irIs<IrTypeArray>(type) ||
           (named && structs.count(named->name));
}

std::string WasmCodegen::isolatedCopyName(const IrType& type) {
    std::string name = "__azora_clone_" + str((long long)isolatedCopies.size());
    return isolatedCopies.getOrPut(shown(type), {name, type}).first;
}

/**
 * A deep copy of [type], as LLVM's isolated copy makes one: a pack's bytes
 * with each pack, array or closure it owns copied in turn (a field moved out
 * is null and stays so); an array's length and slots with each owned element
 * copied; a closure's pair, sharing its counted environment. A pointer or
 * spec value a pack owns has no copy here yet, and says so.
 */
std::string WasmCodegen::renderIsolatedCopy(const std::string& name, const IrType& type, bool blockOnly /*= false*/) {
    std::string body = "  (func $" + name +
                       " (param $self i32) (result i32) (local $copy i32) (local $i i32) (local $size i32) (local $value i32)\n";
    body += "    (if (i32.eqz (local.get $self)) (then (return (i32.const 0))))\n";
    switch (type.kind()) {
    case IrTypeKind::Function:
        body += "    (local.set $copy (call $__alloc (i32.const 8)))\n";
        body += "    (memory.copy (local.get $copy) (local.get $self) (i32.const 8))\n";
        body += "    (local.set $value (i32.load offset=4 (local.get $copy)))\n";
        body += "    (i32.store (local.get $value) (i32.add (i32.load (local.get $value)) (i32.const 1)))\n";
        break;
    case IrTypeKind::Array: {
        const IrTypeArray& array = irCast<IrTypeArray>(type);
        const IrTypeNullable* nullable = irAs<IrTypeNullable>(array.element);
        IrType element = nullable ? nullable->inner : array.element;
        std::string stride = str(wasmSize(array.element));
        body += "    (local.set $size (i32.add (i32.const 4) (i32.mul (i32.load (local.get $self)) (i32.const " + stride + "))))\n";
        body += "    (local.set $copy (call $__alloc (local.get $size)))\n";
        body += "    (memory.copy (local.get $copy) (local.get $self) (local.get $size))\n";
        if (!blockOnly && copiesInIsolation(element)) {
            std::string copyElement = isolatedCopyName(element);
            body += "    (local.set $i (i32.load (local.get $copy)))\n";
            body += "    (block $end (loop $items (br_if $end (i32.eqz (local.get $i)))\n";
            body += "      (local.set $i (i32.sub (local.get $i) (i32.const 1)))\n";
            body += "      (local.set $value (i32.add (local.get $copy) (i32.add (i32.const 4) (i32.mul (local.get $i) (i32.const " + stride +
                    ")))))\n";
            body += "      (i32.store (local.get $value) (call $" + copyElement + " (i32.load (local.get $value))))\n";
            body += "      (br $items)))\n";
        }
        break;
    }
    case IrTypeKind::Named: {
        const IrTypeNamed& named = irCast<IrTypeNamed>(type);
        auto definitionEntry = structDefinitions.find(named.name);
        if (definitionEntry == structDefinitions.end()) {
            failWith(FailureKind::NoSuchElement, "Key " + named.name + " is missing in the map.");
        }
        const IrTopLevelStruct& definition = *definitionEntry->second;
        const PackLayout& layout = layoutOf(named.name);
        body += "    (local.set $copy (call $__alloc (i32.const " + str(layout.size) + ")))\n";
        body += "    (memory.copy (local.get $copy) (local.get $self) (i32.const " + str(layout.size) + "))\n";
        for (size_t index = 0; index < definition.fields.size(); index++) {
            const IrField& field = definition.fields[index];
            if (!field.ownsValue) continue;
            IrType concrete = heldFieldType(definition, index, named);
            if (crossesInCell(concrete) && irIs<IrTypeAny>(field.type)) {
                // The copy gets a cell of its own: each frees the one it holds.
                std::string address = "(i32.add (local.get $copy) (i32.const " + str(slotNamed(layout, field.name).offset) + "))";
                body += cat({"    (local.set $value (i32.wrap_i64 (", wasmLoad(field.type), " ", address, ")))\n"});
                body += "    (if (local.get $value) (then\n";
                bool narrow = IrTypes::optionalInCell(concrete) && !wideOptional(concrete);
                std::string held = narrow ? "i64" : "v128";
                body += cat({"      (local.set $size (call $__alloc (i32.const ", narrow ? "8" : "16", ")))\n"});
                body += cat({"      (", held, ".store (local.get $size) (", held, ".load (local.get $value)))\n"});
                body += cat({"      (", wasmStore(field.type), " ", address, " (i64.extend_i32_u (local.get $size)))))\n"});
                continue;
            }
            const IrTypeNullable* nullable = irAs<IrTypeNullable>(concrete);
            IrType inner = nullable ? nullable->inner : concrete;
            const IrTypeNamed* innerNamed = irAs<IrTypeNamed>(inner);
            if (irIs<IrTypePointer>(inner) || (innerNamed && specTables.count(innerNamed->name))) {
                fail("WebAssembly cannot recursively copy a " + shown(type) + " for 'clone' yet: it owns '" + field.name + ": " +
                     shown(concrete) + "'");
            }
            if (!copiesInIsolation(inner)) continue;
            std::string address = "(i32.add (local.get $copy) (i32.const " + str(slotNamed(layout, field.name).offset) + "))";
            body += cat({"    (local.set $value ", coerceWasm(cat({"(", wasmLoad(field.type), " ", address, ")"}), field.type, inner),
                         ")\n"});
            std::string copied = coerceWasm("(call $" + isolatedCopyName(inner) + " (local.get $value))", inner, field.type);
            body += cat({"    (", wasmStore(field.type), " ", address, " ", copied, ")\n"});
        }
        break;
    }
    case IrTypeKind::String:
        // A String is its byte length, then its UTF-8 bytes: one block.
        body += "    (local.set $size (i32.add (i32.const 4) (i32.load (local.get $self))))\n";
        body += "    (local.set $copy (call $__alloc (local.get $size)))\n";
        body += "    (memory.copy (local.get $copy) (local.get $self) (local.get $size))\n";
        break;
    default: fail("WebAssembly cannot copy a " + shown(type) + " for 'clone' yet");
    }
    body += "    (local.get $copy))\n";
    return body;
}

/**
 * What field [index] of [definition] holds in a [type]: the argument for a
 * field declared as a type parameter; for a pack shaped by them (`a: Box<T>`),
 * that pack with the arguments put in, so the drop and the copy it gets know
 * what it holds. Any other field is as declared (an `Array<T>`'s slots stay
 * erased).
 */
IrType WasmCodegen::heldFieldType(const IrTopLevelStruct& definition, size_t index, const IrTypeNamed& type) {
    const IrField& field = definition.fields[index];
    int32_t position = index < definition.typeParamSlots.size() ? definition.typeParamSlots[index] : -1;
    if (position >= 0) return (size_t)position < type.args.size() ? type.args[(size_t)position] : field.type;
    const IrTypeNamed* shape = irAs<IrTypeNamed>(field.ownershipType);
    if (shape == nullptr || type.args.empty() || !structs.count(shape->name)) return field.type;
    std::function<IrType(const IrType&)> substitute = [&](const IrType& t) -> IrType {
        const IrTypeNamed* named = irAs<IrTypeNamed>(t);
        if (named == nullptr) return t;
        for (size_t i = 0; i < definition.typeParams.size(); i++) {
            if (definition.typeParams[i] == named->name) return i < type.args.size() ? type.args[i] : t;
        }
        std::vector<IrType> args;
        for (const IrType& a : named->args) args.push_back(substitute(a));
        return make(arena, IrTypeNamed{named->name, std::move(args), named->constArgs});
    };
    return substitute(field.ownershipType);
}

std::string WasmCodegen::ownershipDropName(const IrType& type) {
    std::string name = "__azora_drop_pack_" + str((long long)ownershipDrops.size());
    return ownershipDrops.getOrPut(shown(type), {name, type}).first;
}

std::string WasmCodegen::renderOwnershipDrop(const std::string& name, const IrType& rawType) {
    if (irIs<IrTypeFunction>(rawType)) {
        std::string body = "  (func $" + name + " (param $self i32) (local $env i32) (local $refs i32)\n";
        body += "    (if (local.get $self) (then\n";
        body += "      (local.set $env (i32.load offset=4 (local.get $self)))\n";
        body += "      (local.set $refs (i32.sub (i32.load (local.get $env)) (i32.const 1)))\n";
        body += "      (i32.store (local.get $env) (local.get $refs))\n";
        body += "      (if (i32.eqz (local.get $refs)) (then\n";
        for (size_t c = 0; c < closureFunctions.size(); c++) {
            ClosureFunction closure = closureFunctions[c];
            body += "        (if (i32.eq (i32.load offset=4 (local.get $env)) (i32.const " + str(closure.index) + ")) (then\n";
            for (size_t i = closure.captures.size(); i-- > 0;) {
                const ClosureCapture& capture = closure.captures[i];
                if (capture.byRef) continue;
                const IrTypeNullable* nullable = irAs<IrTypeNullable>(capture.type);
                IrType inner = nullable ? nullable->inner : capture.type;
                if (!isOwnedBlock(inner)) continue;
                std::string drop = ownershipDropName(inner);
                body += "          (call $" + drop + " (i32.load offset=" + str(capture.offset) + " (local.get $env)))\n";
            }
            body += "        ))\n";
        }
        body += "        (call $__free (local.get $env))))\n";
        body += "      (call $__free (local.get $self))))\n  )\n";
        return body;
    }
    if (const IrTypeArray* array = irAs<IrTypeArray>(rawType)) {
        const IrTypeNullable* nullable = irAs<IrTypeNullable>(array->element);
        IrType child = nullable ? nullable->inner : array->element;
        std::string body = "  (func $" + name + " (param $self i32) (local $i i32)\n";
        body += "    (if (local.get $self) (then\n";
        if (isOwnedBlock(child)) {
            std::string drop = ownershipDropName(child);
            body += "      (local.set $i (i32.load (local.get $self)))\n";
            body += "      (block $end (loop $items (br_if $end (i32.eqz (local.get $i)))\n";
            body += "        (local.set $i (i32.sub (local.get $i) (i32.const 1)))\n";
            body += "        (call $" + drop +
                    " (i32.load (i32.add (local.get $self) (i32.add (i32.const 4) (i32.mul (local.get $i) (i32.const 4))))))\n";
            body += "        (br $items)))\n";
        }
        body += "      (call $__free (local.get $self))))\n  )\n";
        return body;
    }
    if (const IrTypeTuple* tuple = irAs<IrTypeTuple>(rawType)) {
        const std::vector<IrType>& types = tuple->elements;
        auto [offsets, size] = tupleOffsets(types);
        std::string body = "  (func $" + name + " (param $self i32) (local $owned i64)\n";
        body += "    (if (local.get $self) (then\n";
        if (tupleMayOwn(types)) body += "      (local.set $owned (i64.load offset=" + str(size) + " (local.get $self)))\n";
        for (size_t i = std::min(types.size(), IrExprTupleLit::MOST_OWNED); i-- > 0;) {
            const IrTypeNullable* optional = irAs<IrTypeNullable>(types[i]);
            IrType held = optional ? optional->inner : types[i];
            // What a type parameter's part owns is not said here: a cell, or a block without what it holds.
            bool cell = heldInCell(types[i]) || irIs<IrTypeAny>(types[i]);
            if (!cell && !isOwnedBlock(held)) continue;
            // An owned part is at the address its slot holds, whichever type the slot is read as.
            std::string part = "(i32.wrap_i64 (i64.load offset=" + str(offsets[i]) + " (local.get $self)))";
            std::string drop = cell ? "__free" : ownershipDropName(held);
            body += "      (if (i32.and (i32.wrap_i64 (i64.shr_u (local.get $owned) (i64.const " + str((int)i) + "))) (i32.const 1)) (then (call $" +
                    drop + " " + part + ")))\n";
        }
        body += "      (call $__free (local.get $self))))\n  )\n";
        return body;
    }
    const IrTypeNamed& type = irCast<IrTypeNamed>(rawType);
    auto table = specTables.find(type.name);
    if (table != specTables.end()) {
        std::string body = "  (func $" + name + " (param $self i32)\n";
        body += "    (if (local.get $self) (then\n";
        for (const IrSpecImpl& impl : table->second->impls) {
            std::string drop = ownershipDropName(make(arena, IrTypeNamed{impl.typeName, type.args, {}}));
            body += "      (if (i32.eq (i32.load (local.get $self)) (i32.const " + str(specTypeId(impl.typeName)) +
                    ")) (then (call $" + drop + " (i32.load offset=4 (local.get $self)))))\n";
        }
        body += "      (call $__free (local.get $self))))\n  )\n";
        return body;
    }
    auto definitionEntry = structDefinitions.find(type.name);
    if (definitionEntry == structDefinitions.end()) failWith(FailureKind::NoSuchElement, "Key " + type.name + " is missing in the map.");
    const IrTopLevelStruct& definition = *definitionEntry->second;
    if (definition.isUnion) fail("owned union destruction requires an active-member tag on the WebAssembly target");
    std::string dtor = type.name + "_dtor";
    bool hasDtor = functionParams.count(dtor) != 0;
    std::string body = "  (func $" + name + " (param $self i32) (local $value i32)\n";
    body += "    (if (local.get $self) (then\n";
    if (hasDtor) body += "      (call $" + dtor + " (local.get $self))\n";
    for (size_t index = definition.fields.size(); index-- > 0;) {
        const IrField& field = definition.fields[index];
        if (!field.ownsValue) continue;
        IrType concrete = heldFieldType(definition, index, type);
        // A `T` this type leaves erased - the pack was built by generic code -
        // goes as the pack's drop descriptor for `T` describes it.
        int32_t position = index < definition.typeParamSlots.size() ? definition.typeParamSlots[index] : -1;
        const IrTypeNamed* unnamed = irAs<IrTypeNamed>(concrete);
        bool erased = irIs<IrTypeAny>(field.type) && position >= 0 && (size_t)position < definition.typeParams.size() &&
                      (irIs<IrTypeAny>(concrete) || (unnamed && unnamed->args.empty() && !declaredTypeNames.count(unnamed->name)));
        if (erased && functionParams.count("__witness_drop")) {
            std::string drop = OwnershipCleanup::dropField(definition.typeParams[(size_t)position]);
            const IrField* described = nullptr;
            for (const IrField& f : definition.fields) {
                if (f.name == drop) described = &f;
            }
            if (described) {
                const PackLayout& layout = layoutOf(type.name);
                std::string address = "(i32.add (local.get $self) (i32.const " + str(slotNamed(layout, field.name).offset) + "))";
                std::string descriptor = cat({"(", wasmLoad(described->type), " (i32.add (local.get $self) (i32.const ",
                                              str(slotNamed(layout, drop).offset), ")))"});
                std::string value = presentNullable(cat({"(", wasmLoad(field.type), " ", address, ")"}));
                body += "      (call $__witness_drop " + descriptor + " " + value + ")\n";
                body += cat({"      (", wasmStore(field.type), " ", address, " ", wasmZero(field.type), ")\n"});
                continue;
            }
        }
        if (crossesInCell(concrete) && irIs<IrTypeAny>(field.type)) {
            // A 16-byte value in an erased slot: the cell the slot points at is the pack's.
            std::string address = "(i32.add (local.get $self) (i32.const " + str(slotNamed(layoutOf(type.name), field.name).offset) + "))";
            body += cat({"      (local.set $value (i32.wrap_i64 (", wasmLoad(field.type), " ", address, ")))\n"});
            body += cat({"      (", wasmStore(field.type), " ", address, " ", wasmZero(field.type), ")\n"});
            body += "      (call $__free (local.get $value))\n";
            continue;
        }
        const IrTypeNullable* nullable = irAs<IrTypeNullable>(concrete);
        IrType inner = nullable ? nullable->inner : concrete;
        bool ownedBlock = isOwnedBlock(inner);
        bool ownedPointer = irIs<IrTypePointer>(inner) && !hasDtor && !contains(type.name, "Weak");
        if (!ownedBlock && !ownedPointer) continue;
        if (ownedPointer && irIs<IrTypeNamed>(irCast<IrTypePointer>(inner).inner)) {
            fail("owned pack pointee destruction is not supported by the WebAssembly target");
        }
        int32_t offset = slotNamed(layoutOf(type.name), field.name).offset;
        std::string address = "(i32.add (local.get $self) (i32.const " + str(offset) + "))";
        std::string read = cat({"(", wasmLoad(field.type), " ", address, ")"});
        std::string value = coerceWasm(read, field.type, concrete);
        body += "      (local.set $value " + value + ")\n";
        body += cat({"      (", wasmStore(field.type), " ", address, " ", wasmZero(field.type), ")\n"});
        std::string drop = ownedBlock ? ownershipDropName(inner) : "__free";
        body += "      (call $" + drop + " (local.get $value))\n";
    }
    body += "      (call $__free (local.get $self))))\n  )\n";
    return body;
}

}  // namespace azora
