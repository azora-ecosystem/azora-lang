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
        std::string t = newTemp("i32");
        std::string value = "(local.tee " + t + " " + emitExpr(single(expr.args)) + ")";
        lentValues.push_back(freeText("(local.get " + t + ")"));
        return value;
    }
    // Whatever it is given to frees it, once done.
    if (expr.name == "__temporary" || expr.name == "__temporaryUnlessReturned") return emitTemporary(expr);
    size_t mark = lentValues.size();
    std::string value = emitCallValue(expr, cellResult);
    return freeLentValues(value, expr.type, mark);
}

/** `async { … }`: the block runs where it is written, as the body of an `async func` does where that is called. */
std::string WasmCodegen::emitTaskBlock(const IrExprCall& expr) {
    const IrExpr& block = expr.args[0];
    IrType type = typeOf(block);
    const IrType& answer = irCast<IrTypeFunction>(type).ret;
    std::string closure = newTemp("i32");
    std::string made = "(local.set " + closure + " " + emitExpr(block) + ")";
    std::string called = cat({"(call_indirect (type $", closureTypeName(type), ") (i32.load offset=4 (local.get ", closure, ")) (i32.load (local.get ", closure, ")))"});
    std::string freed = "(call $" + ownershipDropName(type) + " (local.get " + closure + "))";
    if (!hasFunctionResult(answer)) return wrapCallResult(expr.type, cat({"(block ", made, " ", called, " ", freed, ")"}));
    std::string result = newTemp(wasmType(answer));
    return wrapCallResult(expr.type, cat({"(block (result ", wasmType(answer), ") ", made, " (local.set ", result, " ", called, ") ", freed,
                                          " (local.get ", result, "))"}));
}

/** The instruction that takes one owner from [text], and frees it when that was the last; a constant stays. */
std::string WasmCodegen::freeText(const std::string& text) {
    usesAlloc = true;
    return "(call $__free " + text + ")";
}

/** [text] with one owner more, for a place that keeps it. */
std::string WasmCodegen::keptText(const std::string& text) {
    usesAlloc = true;
    usesTextKeep = true;
    return "(call $__text_keep " + text + ")";
}

/**
 * Stores the text [value] at [address], a slot of [type]. The text there loses
 * an owner, be it the same one: the new one came with its own. A slot whose
 * text was moved out holds none.
 */
std::string WasmCodegen::storeText(const IrType& type, const std::string& address, const std::string& value) {
    std::string at = newTemp("i32");
    std::string next = newTemp(wasmType(type));
    std::string before = newTemp(wasmType(type));
    std::string old = "(local.get " + before + ")";
    // A `T?`: what it holds, beside whether there is one.
    if (wasmType(type) == "v128") old = "(i64x2.extract_lane 0 " + old + ")";
    if (wasmType(type) != "i32") old = "(i32.wrap_i64 " + old + ")";
    return cat({"(local.set ", at, " ", address, ") (local.set ", next, " ", value, ") (local.set ", before, " (", wasmLoad(type), " (local.get ", at,
                "))) (", wasmStore(type), " (local.get ", at, ") (local.get ", next, ")) ", freeText(old)});
}

/** What frees the values lent since there were [mark] of them. */
std::vector<std::string> WasmCodegen::takeLentValues(size_t mark) {
    std::vector<std::string> frees(lentValues.begin() + (std::ptrdiff_t)mark, lentValues.end());
    lentValues.resize(mark);
    return frees;
}

/** [value], of [type], with each value lent to compute it since there were [mark] of them freed after it. */
std::string WasmCodegen::freeLentValues(const std::string& value, const IrType& type, size_t mark) {
    return lentValues.size() == mark ? value : freeLent(value, type, takeLentValues(mark), returnableValues.size());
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
    if (expr.name == "__delay" && live) {
        return wrapCallResult(expr.type, "(call $__live_delay " + emitAs(single(expr.args), IrTypes::intType()) + ")");
    }
    if (expr.name == "__delay") fail("WebAssembly delay requires a host clock, which this target does not support yet");
    // not exist would fail later, in the assembler, without a name.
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
    // Wasm keeps erased elements in eight-byte slots. The array needs the
    // concrete drop kind from __witness_elements even inside a generic pack.
    if (expr.name == "__elementBytes") {
        IrType type = typeOf(single(expr.args));
        const auto* optional = irAs<IrTypeNullable>(type);
        if (!isOwnedBlock(optional ? optional->inner : type) && !crossesInCell(type)) return "(i32.const 0)";
        return "(i32.const " + str(elementKind(type, IrTypes::any(), true)) + ")";
    }
    if (expr.name == "__panic") {
        // `unreachable` is Wasm's bottom instruction: the trap says nothing, so the message goes out before it.
        return "(block (result i32) (call $print_str " + stringify(single(expr.args)) + ") unreachable)";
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
        if (TextCleanup::isText(type)) return keptText(emitExpr(value));
        // A missing closure is zero, which its copy answers with.
        if (const IrTypeNullable* optional = irAs<IrTypeNullable>(type); optional && isClosure(optional->inner)) type = optional->inner;
        if (!copiesInIsolation(type)) fail("WebAssembly cannot copy a " + toString(type) + " for 'clone' yet");
        usesAlloc = true;
        std::string copy = isolatedCopyName(type);
        return "(call $" + copy + " " + emitExpr(value) + ")";
    }
    // An array's own block, whose slots hold what the first's do.
    if (expr.name == "__blockCopy") {
        const IrExpr& array = single(expr.args);
        usesAlloc = true;
        if (irIs<IrTypePointer>(typeOf(array))) return emitBlockLike(emitExpr(array), true);
        std::string name = "__azora_clone_" + str((long long)isolatedCopies.size());
        std::string copy = isolatedCopies.getOrPut(BLOCK_ONLY + shown(typeOf(array)), {name, typeOf(array)}).first;
        return "(call $" + copy + " " + emitExpr(array) + ")";
    }
    // A block with as many slots as the pointer's, which knows what they hold; they are empty.
    if (expr.name == "__blockLike") return emitBlockLike(emitExpr(single(expr.args)), false);
    // How many slots the block behind a pointer has room for; those it was not made with are empty.
    if (expr.name == "__blockSlots") {
        const IrExpr& pointer = single(expr.args);
        usesAlloc = true;
        std::string bytes = "(call $__block_bytes " + emitExpr(pointer) + ")";
        return cat({"(i32.div_u ", bytes, " (i32.const ", str(wasmSize(irCast<IrTypePointer>(typeOf(pointer)).slot())), "))"});
    }
    if (expr.name == "__alloc") return emitPointerAlloc(expr);
    if (expr.name == "__allocBuffer") return emitPointerBufferAlloc(expr);
    if (expr.name == "__ptrAdd" || expr.name == "__ptrSub" || expr.name == "__ptrDiff") {
        const IrExpr& base = component(expr.args, 0);
        const IrExpr& other = component(expr.args, 1);
        std::string stride = "(i32.const " + str(wasmSize(irCast<IrTypePointer>(typeOf(base)).slot())) + ")";
        std::string pointer = emitExpr(base);
        std::string value = emitExpr(other);
        if (expr.name == "__ptrDiff") return cat({"(i32.div_s (i32.sub ", pointer, " ", value, ") ", stride, ")"});
        std::string index = coerceWasm(value, typeOf(other), IrTypes::intType());
        return cat({expr.name == "__ptrAdd" ? "(i32.add " : "(i32.sub ", pointer, " (i32.mul ", index, " ", stride, "))"});
    }
    if (expr.name == "__deref") {
        const IrExpr& pointer = single(expr.args);
        const IrTypePointer* pointerType = irAs<IrTypePointer>(typeOf(pointer));
        IrType pointee = pointerType ? pointerType->slot() : expr.type;
        return coerceWasm(cat({"(", wasmLoad(pointee), " ", emitExpr(pointer), ")"}), pointee, expr.type);
    }
    if (expr.name == "__derefAssign") {
        const IrExpr& pointer = component(expr.args, 0);
        const IrExpr& value = component(expr.args, 1);
        const IrTypePointer* pointerType = irAs<IrTypePointer>(typeOf(pointer));
        IrType pointee = pointerType ? pointerType->slot() : typeOf(value);
        std::string stored = coerceWasm(emitExpr(value), typeOf(value), pointee);
        if (TextCleanup::isText(pointee)) return wrapCallResult(expr.type, storeText(pointee, emitExpr(pointer), stored));
        return wrapCallResult(expr.type, cat({"(", wasmStore(pointee), " ", emitExpr(pointer), " ", stored, ")"}));
    }
    if (expr.name == "__take" || expr.name == "__lift") {
        const IrExpr& place = single(expr.args);
        const IrExprVar* var = as<IrExprVar>(place);
        std::string worked = var ? lazyInitialization(var->name) : "";
        if (worked.empty()) return emitOwnershipTake(place);
        return cat({"(block (result ", wasmType(typeOf(place)), ") ", worked, " ", emitOwnershipTake(place), ")"});
    }
    if (expr.name == TextCleanup::FREE_TEXT) {
        // A variable is left without one: its block's end and the function's may both come here.
        const IrExpr& text = single(expr.args);
        return wrapCallResult(expr.type, freeText(is<IrExprVar>(text) ? emitOwnershipTake(text) : emitExpr(text)));
    }
    if (expr.name == TextCleanup::KEEP_TEXT) {
        // One read out of a value made for that alone has its owner before the value goes.
        const IrExpr& text = single(expr.args);
        bool read = is<IrExprMember>(text) || is<IrExprIndex>(text) || is<IrExprTupleAccess>(text);
        return keptText(read ? emitRead(text) : emitExpr(text));
    }
    if (expr.name == "__replace") return wrapCallResult(expr.type, emitReplace(expr));
    if (expr.name == "__held") {
        // Kept in the statement's own local; one of an earlier turn of a loop goes first.
        const IrExprVar& place = cast<IrExprVar>(expr.args[0]);
        IrType type = typeOf(expr.args[1]);
        std::string value = newTemp(wasmType(type));
        std::string read = "(local.get " + value + ")";
        return cat({"(block (result ", wasmType(type), ") (local.set ", value, " ", knowingElements(emitExpr(expr.args[1]), type), ") ", emitPurge(expr.args[0]), " ",
                    storeVariable(place.name, place.type, coerceWasm(read, type, place.type)), " ", read, ")"});
    }
    if (expr.name == "__purge") return wrapCallResult(expr.type, emitPurge(single(expr.args)));
    if (expr.name == "async" && expr.args.size() == 1 && is<IrExprLambda>(expr.args[0])) return emitTaskBlock(expr);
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
        size_t returnable = returnableValues.size();
        for (size_t i = 0; i < expr.args.size(); i++) {
            IrType from = typeOf(expr.args[i]);
            std::string value;
            if (handsBack(callable, (int32_t)i)) {
                value = coerceWasm(emitLent(expr.args[i], i, declared[i], places), from, declared[i]);
            } else if (i < declared.size()) {
                value = coerceWasm(emitExpr(expr.args[i]), from, declared[i]);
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
        std::string called = cat({"(call_indirect (type $", typeName, ") ", operands, ")"});
        if (expr.keepsCallee) {
            // The closure may be replaced while it runs: what it captured has one more owner until then.
            std::string kept = newTemp("i32");
            std::string count = "(i32.load (local.get " + kept + "))";
            std::string retained = cat({"(local.set ", kept, " ", environment, ") (i32.store (local.get ", kept, ") (i32.add ", count, " (i32.const 1))) "});
            std::string released = cat({" (call $", closureRelease(receiverType), " (local.get ", kept, "))"});
            if (hasFunctionResult(callable.ret)) {
                std::string answer = newTemp(wasmType(callable.ret));
                called = cat({retained, "(local.set ", answer, " ", called, ")", released, " (local.get ", answer, ")"});
            } else {
                called = retained + called + released;
            }
        }
        std::string call = cat({"(block", result, " ", "(local.set ", closure, " ", emitExpr(expr.receiver), ") ", called, ")"});
        call = takeBack(call, callable.ret, places);
        return freeLent(wrapCallResult(expr.type, callResult(call, callable.ret, expr.type)), expr.type, lent, returnable);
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
        // Only a variant enum's value begins with the name it is asked for.
        const IrTypeNamed* asked = irAs<IrTypeNamed>(typeOf(component(expr.args, 0)));
        if (!irIs<IrTypeVariant>(typeOf(component(expr.args, 0))) && (!asked || structs.count(asked->name))) {
            fail("WebAssembly cannot tell whether an 'Any' is a " + cast<IrExprStringLiteral>(expr.args.back()).value + " yet: "
                 "nothing in an 'Any' that was stored says what it holds; ask where its type is known, or keep it as a 'variant enum' or behind a 'spec'");
        }
        usesIsCheck = true;
    }
    if (expr.name == "__inject") return emitInject(expr);
    // `Array::fill<T>(count)` → `[ len, T×count ]`, each slot as wide as an
    // array literal's (a `Double` takes eight bytes); `__alloc` zeroes it.
    if (callDenotesBuiltin(expr.name, "Array_fill")) {
        usesAlloc = true;
        std::string count = emitExpr(component(expr.args, 0));
        const IrTypeArray* array = irAs<IrTypeArray>(expr.type);
        int32_t stride = wasmSize(array ? array->element : IrTypes::any());
        std::string allocated = "(call $__array_alloc " + count + " (i32.const " + str(stride) + "))";
        if (!array || array->lent || !irIs<IrTypeAny>(array->element) || expr.args.size() != 2) return allocated;
        std::string base = newTemp("i32"), kind = newTemp("i32");
        return cat({"(block (result i32) (local.set ", base, " ", allocated, ") (local.set ", kind, " ", emitExpr(expr.args[1]),
                    ") (if (local.get ", kind, ") (then (call $__holds (local.get ", base, ") (local.get ", kind, ")))) (local.get ", base, "))"});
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
    // A wide optional copies its payload out before the erased result and loans expire.
    bool readOut = crossesInCell(expr.type);
    std::vector<std::string> lentCells;
    std::vector<std::string> lent;
    size_t owners = unfinished.size();
    size_t texts = lentValues.size();
    size_t returnable = returnableValues.size();
    std::vector<LentPlace> places;
    auto exclusive = placeParams.find(expr.name);
    std::string args;
    for (size_t i = 0; i < expr.args.size(); i++) {
        const IrExpr& arg = expr.args[i];
        const IrType* param = declared != nullptr && i < declared->size() ? &(*declared)[i] : nullptr;
        // A pack seen through a spec at an erased parameter is that spec's argument, then erased.
        const IrExprNumCast* view = param ? viewAtErased(arg, *param) : nullptr;
        bool written = param && exclusive != placeParams.end() && exclusive->second.contains((int32_t)i);
        std::string emitted = written ? emitLent(arg, i, *param, places) : emitExpr(view ? view->value : arg);
        if (expr.transfersAt(i)) {
            IrType type = typeOf(view ? view->value : arg);
            if (const auto* optional = irAs<IrTypeNullable>(type)) type = optional->inner;
            if (isOwnedBlock(type) && wasmType(type) == "i32") {
                std::string local = newTemp("i32");
                emitted = "(local.tee " + local + " " + emitted + ")";
                unfinished.push_back([this, type, local] { return "(call $" + ownershipDropName(type) + " (local.get " + local + "))"; });
            }
        }
        if (isLentCell(arg, readOut)) {
            // An erased optional holds the cell's address beside its flag: none when it is absent.
            bool beside = isFlagged(typeOf(arg));
            std::string cell = newTemp(beside ? "v128" : "i64");
            std::string slot = "(local.get " + cell + ")";
            lentCells.push_back(beside ? heldBits(slot) : slot);
            emitted = "(local.tee " + cell + " " + emitted + ")";
        }
        // Who only looks at a value puts nothing else in it, and frees nothing of it.
        auto looked = sharedParams.find(expr.name);
        if (param && !externs.contains(expr.name) && !(looked != sharedParams.end() && looked->second.contains((int32_t)i))) {
            emitted = knowingElements(emitted, typeOf(view ? view->value : arg));
        }
        if (param) {
            emitted = asArgument(expr.name, (int32_t)i, [&] {
                if (!view) return coerceWasm(emitted, typeOf(arg), *param);
                return coerceWasm(coerceWasm(emitted, typeOf(view->value), view->type), view->type, *param);
            });
        }
        if (i > 0) args += " ";
        args += emitted;
    }
    unfinished.resize(owners);
    // Freed before a failure is passed on.
    for (std::string& freed : takeLentValues(texts)) lent.push_back(std::move(freed));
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
        frees += freeUnlessReturned("", expr.type, returnable);
        value = "(block (result " + wasmType(expr.type) + ") (local.set " + held + " " + read + ") " + frees + " (local.get " + held + "))";
    } else {
        for (const std::string& cell : lentCells) lent.push_back("(call $__free (i32.wrap_i64 " + cell + "))");
        value = knowingElements(wrapCallResult(expr.type, callResult(call, physical, expr.type)), expr.type);
        value = freeLent(value, expr.type, lent, returnable);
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

/**
 * `__temporary(x)`: a value made for the operation it is given to, which
 * frees it once done; `__temporaryUnlessReturned(x)`: unless it answered with
 * that very value. What the operation took out of it is no longer in it. The
 * cell of a 16-byte value is its call's to free (isLentCell).
 */
std::string WasmCodegen::emitTemporary(const IrExprCall& expr) {
    const IrExpr& given = single(expr.args);
    IrType type = typeOf(given);
    // A type parameter's value is destroyed as what it was made as.
    const IrExpr* made = &given;
    while (const IrExprNumCast* seen = as<IrExprNumCast>(*made)) {
        const IrTypeNullable* optional = irAs<IrTypeNullable>(typeOf(*made));
        if (!irIs<IrTypeAny>(optional ? optional->inner : typeOf(*made))) break;
        made = &seen->value;
    }
    IrType held = typeOf(*made);
    const IrTypeNullable* optional = irAs<IrTypeNullable>(held);
    if (optional) held = optional->inner;
    if (!isOwnedBlock(held)) return emitExpr(given);
    std::string scalar = wasmType(type);
    std::string local = newTemp(scalar);
    std::string value = "(local.tee " + local + " " + emitExpr(given) + ")";
    std::string bits = isFlagged(type) ? heldBits("(local.get " + local + ")") : "(local.get " + local + ")";
    std::string address = scalar == "i32" ? bits : "(i32.wrap_i64 " + bits + ")";
    std::string freed = "(call $" + ownershipDropName(held) + " " + address + ")";
    usesAlloc = true;
    if (expr.name == "__temporaryUnlessReturned") returnableValues.emplace_back(address, freed);
    else lentValues.push_back(freed);
    return value;
}

/**
 * What frees the values given to a call for it to hand back, since there were
 * [returnable] of them, once its [result], of [type], is known: each but the
 * one it answered with. Two may be one text, given twice with an owner each:
 * the answer has one of the two.
 */
std::string WasmCodegen::freeUnlessReturned(const std::string& result, const IrType& type, size_t returnable) {
    std::string frees;
    std::string answer;
    const IrTypeNullable* optional = irAs<IrTypeNullable>(type);
    if (wasmType(type) == "i32" && isOwnedBlock(optional ? optional->inner : type)) answer = result;
    else if (irIs<IrTypeAny>(type)) answer = "(i32.wrap_i64 " + result + ")";
    else if (isFlagged(type) && irIs<IrTypeAny>(optional->inner)) answer = "(i32.wrap_i64 " + heldBits(result) + ")";
    if (!answer.empty() && returnableValues.size() > returnable) {
        std::string rest = newTemp("i32");
        frees += " (local.set " + rest + " " + answer + ")";
        for (size_t i = returnable; i < returnableValues.size(); i++) {
            const auto& [address, freed] = returnableValues[i];
            frees += " (if (i32.eq " + address + " (local.get " + rest + ")) (then (local.set " + rest + " (i32.const -1))) (else " + freed + "))";
        }
    } else {
        for (size_t i = returnable; i < returnableValues.size(); i++) frees += " " + returnableValues[i].second;
    }
    returnableValues.resize(returnable);
    return frees;
}

/** [value], a call's, with what frees each allocation it was [lent], and each value it was given since [returnable] and did not hand back, run once it has been computed. */
std::string WasmCodegen::freeLent(const std::string& value, const IrType& type, const std::vector<std::string>& lent, size_t returnable) {
    if (lent.empty() && returnableValues.size() == returnable) return value;
    std::string scalar = hasFunctionResult(type) ? wasmType(type) : "i32";
    std::string result = newTemp(scalar);
    std::string frees;
    for (size_t i = 0; i < lent.size(); i++) {
        if (i > 0) frees += " ";
        frees += lent[i];
    }
    frees += freeUnlessReturned("(local.get " + result + ")", type, returnable);
    return "(block (result " + scalar + ") (local.set " + result + " " + value + ") " + frees + " (local.get " + result + "))";
}

/**
 * `inject T`: the program's one `T`, built by `__singleton_T` the first time it
 * is asked for. A builder that asks for what it is building is a panic.
 */
std::string WasmCodegen::emitInject(const IrExprCall& expr) {
    const IrExprStringLiteral* literal = expr.args.size() == 1 ? as<IrExprStringLiteral>(expr.args[0]) : nullptr;
    if (literal == nullptr) fail("WebAssembly inject lowering requires a type name");
    const std::string& typeName = literal->value;
    std::string factory = "__singleton_" + removePrefix(typeName, "__");
    auto found = functionResults.find(factory);
    if (found == functionResults.end()) fail("no singleton factory for '" + typeName + "' - is it declared as `solo`?");
    IrType factoryType = found->second;
    std::string name = symbolSafe(typeName);
    std::string instance = "$__azora_singleton_" + name;
    std::string building = instance + "_building";
    std::string scalar = wasmType(factoryType);
    if (injectedSingletons.add(name)) {
        std::string text = "(i32.const " + str(internString("panic: " + injectsItself(typeName))) + ")";
        injectedFunctions += cat({"  (global ", instance, " (mut ", scalar, ") ", wasmZero(factoryType), ")\n",
                                  "  (global ", building, " (mut i32) (i32.const 0))\n",
                                  "  (func $__azora_inject_", name, " (result ", scalar, ")\n",
                                  "    (if (", scalar, ".eqz (global.get ", instance, ")) (then\n",
                                  "      (if (global.get ", building, ") (then (call $print_str ", text, ") unreachable))\n",
                                  "      (global.set ", building, " (i32.const 1))\n",
                                  "      (global.set ", instance, " (call $", factory, "))\n",
                                  "      (global.set ", building, " (i32.const 0))))\n",
                                  "    (global.get ", instance, "))\n"});
    }
    return coerceWasm("(call $__azora_inject_" + name + ")", factoryType, expr.type);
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
        std::string optional = "(local.get " + held + ")";
        // An erased `T?` that holds something gives the slot it holds.
        bool slotted = irIs<IrTypeAny>(nullableInner(irCast<IrTypeNullable>(leftType))) && irIs<IrTypeAny>(expr.type);
        std::string value = slotted ? heldBits(optional) : coerceWasm(optional, leftType, expr.type);
        return cat({"(block (result ", resultType, ") (local.set ", held, " ", emitExpr(left), ") ", "(if (result ", resultType,
                    ") (i32.eqz ", presenceOf(optional), ") ", "(then ", emitAs(right, expr.type), ") ", "(else ", value, ")))"});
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
    // What is neither a number nor text is rendered here too, or refused.
    bool plain = irIs<IrTypeString>(type) || irIs<IrTypeBool>(type) || (IrTypes::isInteger(type) && !isUnsignedNumber(type) && !isWide(type));
    if (!plain) return printText(operation, textOfValue(value, type));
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
    return "(block " + print + " " + freeText(held.built) + ")";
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
    if (hasFunctionResult(physical) && hasFunctionResult(expected)) return coerceWasm(keepWide(call, physical), physical, expected);
    return call;
}

/** Turns an erased Unit/Nothing call into a value-shaped Wasm expression. */
// static
std::string WasmCodegen::wrapCallResult(const IrType& type, const std::string& call) {
    // A task ran where it was started, so its value is what the call answered.
    if (const IrTypeTask* task = irAs<IrTypeTask>(type)) return wrapCallResult(task->result, call);
    if (irIs<IrTypeUnit>(type)) return "(block (result i32) " + call + " (i32.const 0))";
    if (irIs<IrTypeNothing>(type)) return "(block (result i32) " + call + " unreachable)";
    return call;
}

int32_t WasmCodegen::elementKind(const IrType& element, const IrType& slot, bool array) {
    std::string key = cat({array ? "array " : "buffer ", str(wasmSize(slot)), " ", shown(element)});
    return elementKinds.getOrPut(key, ElementKind{(int32_t)elementKinds.size() + 1, element, slot, array}).index;
}

// Record the concrete slot destructor at allocation, before the pointer can
// cross a generic boundary. __free walks the remaining non-moved slots.
std::string WasmCodegen::allocateBuffer(const std::string& count, const IrType& element, const IrType& slot) {
    std::string allocation = "(call $__alloc_buffer " + count + " (i32.const " + str(wasmSize(slot)) + "))";
    const IrTypeNullable* optional = irAs<IrTypeNullable>(element);
    const IrType& inner = optional ? optional->inner : element;
    if (!isOwnedBlock(inner)) return allocation;
    std::string p = newTemp("i32");
    return "(block (result i32) (local.set " + p + " " + allocation + ") (call $__holds (local.get " + p +
           ") (i32.const " + str(elementKind(element, slot, false)) + ")) (local.get " + p + "))";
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
        if (pointerType != nullptr && wasmSize(pointerType->slot()) != stride) {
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
               " " + allocateBuffer("(i32.load (local.get " + source + "))", array->element, array->element) + ") (memory.copy (local.get " +
               block + ") " + items + bytes + ") " + emptied + "(local.get " + block + "))";
    }
    // The block holds the pointee type, which is erased behind a `T*`.
    IrType pointee = pointerType ? pointerType->slot() : valueType;
    std::string slot = newTemp(wasmType(pointee));
    return cat({"(block (result i32) (local.set ", slot, " ", coerceWasm(value, valueType, pointee), ") ", "(local.set ", block,
                " ", allocateBuffer("(i32.const 1)", valueType, pointee), ") (", wasmStore(pointee), " (local.get ", block,
                ") (local.get ", slot, ")) ", "(local.get ", block, "))"});
}

/** Another block like the one behind [pointer], which is there: of its size, freed alike; [filled] with the same, else empty. */
std::string WasmCodegen::emitBlockLike(const std::string& pointer, bool filled) {
    std::string first = newTemp("i32");
    std::string block = newTemp("i32");
    std::string read = "(local.get " + first + ")";
    std::string bytes = "(call $__block_bytes " + read + ")";
    std::string filling = filled ? cat({"(memory.copy (local.get ", block, ") ", read, " ", bytes, ") "}) : "";
    return cat({"(block (result i32) (local.set ", first, " ", pointer, ") (local.set ", block, " (call $__holds_as (call $__alloc ", bytes, ") ", read,
                ")) ", filling, "(local.get ", block, "))"});
}

/** `alloc .[count]` - `count` zeroed elements; a negative or oversized count traps. */
std::string WasmCodegen::emitPointerBufferAlloc(const IrExprCall& expr) {
    usesAlloc = true;
    const IrTypePointer* pointerType = irAs<IrTypePointer>(expr.type);
    if (pointerType == nullptr) fail("buffer allocation must produce a pointer, got " + toString(expr.type));
    IrType element = pointerType->slot();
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
    return allocateBuffer(count, pointerType->inner, element);
}

/**
 * `take place`: the place's value, leaving zero in its storage so nothing
 * else owns it.
 */
std::string WasmCodegen::emitOwnershipTake(const IrExpr& place) {
    IrType placeType = typeOf(place);
    std::string result = newTemp(wasmType(placeType));
    std::optional<std::string> address;
    IrType stored = placeType;
    if (const IrExprMember* member = as<IrExprMember>(place)) {
        if (auto offset = payloadOffset(*member)) return emitPayload(emitExpr(member->target), *offset, placeType, true);
        address = fieldAddr(member->target, member->name);
        stored = fieldSlot(member->target, member->name).type;
    } else if (const IrExprIndex* index = as<IrExprIndex>(place)) {
        address = elemAddr(index->target, index->index);
        if (irIs<IrTypePointer>(typeOf(index->target))) stored = elementType(index->target);
    } else if (const IrExprCall* call = as<IrExprCall>(place); call && call->name == "__deref") {
        const IrExpr& pointer = single(call->args);
        address = emitExpr(pointer);
        if (const IrTypePointer* type = irAs<IrTypePointer>(typeOf(pointer))) stored = type->slot();
    } else if (const IrExprTupleAccess* part = as<IrExprTupleAccess>(place)) {
        IrType targetType = typeOf(part->target);
        const IrTypeTuple* tuple = irAs<IrTypeTuple>(targetType);
        if (tuple == nullptr) return emitExpr(place);
        // A part held as its bits, or in a cell, is only read: the tuple goes on having it.
        const IrType& component = tuple->elements.at((size_t)part->index);
        if (!tupleMayOwn({component}) || heldInCell(component) || wideOptional(component)) return emitExpr(place);
        std::string whole = newTemp("i32");
        std::string slot = "(i32.add (local.get " + whole + ") (i32.const " + str(tupleOffsets(tuple->elements).first.at((size_t)part->index)) + "))";
        return cat({"(block (result ", wasmType(placeType), ") (local.set ", whole, " ", emitExpr(part->target), ") (local.set ", result, " ",
                    emitTupleComponent("(local.get " + whole + ")", tuple->elements, part->index, placeType), ") (i64.store ", slot,
                    " (i64.const 0)) (local.get ", result, "))"});
    }
    if (address) {
        std::string slot = newTemp("i32");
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
        return cat({"(block (result ", wasmType(placeType), ") (local.set ", result, " ", loadVariable(var->name, placeType), ") ", clear,
                    " (local.get ", result, "))"});
    }
    return emitExpr(place);
}

/**
 * `purge pointer` returns the pointer's block to the allocator. It releases
 * any slots the buffer still owns. A moved slot was cleared by the take.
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
    // A catch owns the error until it is moved or this cleanup runs.
    if (irIs<IrTypeAny>(type)) {
        usesVariantDrop = true;
        return "(call $__variant_drop (i32.wrap_i64 " + emitOwnershipTake(value) + "))";
    }
    const IrTypePointer* pointer = irAs<IrTypePointer>(type);
    if (pointer == nullptr) fail("purge of " + toString(type) + " is not supported by the WebAssembly target");
    return "(call $__free " + emitOwnershipTake(value) + ")";
}

/** A pack, an array or a closure, which `clone` copies rather than shares, or a text, which gets one owner more. */
bool WasmCodegen::copiesInIsolation(const IrType& type) {
    const IrTypeNamed* named = irAs<IrTypeNamed>(type);
    return irIs<IrTypeString>(type) || irIs<IrTypeFunction>(type) || irIs<IrTypeArray>(type) ||
           (named && structs.count(named->name));
}

std::string WasmCodegen::isolatedCopyName(const IrType& type) {
    if (irIs<IrTypeString>(type)) {
        usesTextKeep = true;
        return "__text_keep";
    }
    std::string name = "__azora_clone_" + str((long long)isolatedCopies.size());
    return isolatedCopies.getOrPut(shown(type), {name, type}).first;
}

/**
 * A deep copy of [type], as LLVM's isolated copy makes one: a pack's bytes
 * with each pack, array or closure it owns copied in turn (a field moved out
 * is null and stays so), and one owner more for each text; an array's length
 * and slots with each owned element copied; a closure's pair, sharing its counted environment.
 * ValueCopies handles owned pointer blocks. As in the drop, a pack with a destructor
 * manages its own pointers and a weak reference only shares its address.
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
        std::string stride = arrayStride("$self", array.element);
        body += "    (local.set $size (i32.add (i32.const 4) (i32.mul (i32.load (local.get $self)) " + stride + ")))\n";
        body += "    (local.set $copy (call $__array_alloc (i32.load (local.get $self)) " + stride + "))\n";
        body += "    (memory.copy (local.get $copy) (local.get $self) (local.get $size))\n";
        if (!array.lent && (wideOptional(array.element) || (!blockOnly && copiesInIsolation(element)))) {
            bool wide = wideOptional(array.element);
            std::string copyElement = wide ? optionalCell(array.element) + "copy" : isolatedCopyName(element);
            body += "    (local.set $i (i32.load (local.get $copy)))\n";
            body += "    (block $end (loop $items (br_if $end (i32.eqz (local.get $i)))\n";
            body += "      (local.set $i (i32.sub (local.get $i) (i32.const 1)))\n";
            body += "      (local.set $value (i32.add (local.get $copy) (i32.add (i32.const 4) (i32.mul (local.get $i) " + stride +
                    "))))\n";
            std::string word = wide ? "v128" : "i32";
            body += "      (" + word + ".store (local.get $value) (call $" + copyElement + " (" + word + ".load (local.get $value))))\n";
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
            if (std::optional<IrType> cell = cellOf(concrete, field.type)) {
                // The copy gets a cell of its own: each frees the one it holds.
                std::string address = "(i32.add (local.get $copy) (i32.const " + str(slotNamed(layout, field.name).offset) + "))";
                body += cat({"    (local.set $value (i32.wrap_i64 (i64.load ", address, ")))\n"});
                body += "    (if (local.get $value) (then\n";
                bool narrow = IrTypes::optionalInCell(*cell) && !wideOptional(*cell);
                std::string held = narrow ? "i64" : "v128";
                body += cat({"      (local.set $size (call $__alloc (i32.const ", narrow ? "8" : "16", ")))\n"});
                body += cat({"      (", held, ".store (local.get $size) (", held, ".load (local.get $value)))\n"});
                body += cat({"      (i64.store ", address, " (i64.extend_i32_u (local.get $size)))))\n"});
                continue;
            }
            const IrTypeNullable* nullable = irAs<IrTypeNullable>(concrete);
            IrType inner = nullable ? nullable->inner : concrete;
            const IrTypeNamed* innerNamed = irAs<IrTypeNamed>(inner);
            if (irIs<IrTypePointer>(inner) && (functionParams.count(named.name + "_dtor") || contains(named.name, "Weak"))) continue;
            if (irIs<IrTypePointer>(inner) || (innerNamed && specTables.count(innerNamed->name))) {
                fail("WebAssembly cannot recursively copy a " + shown(type) + " for 'clone' yet: it owns '" + field.name + ": " +
                     shown(concrete) + "'");
            }
            // Whose text a union holds is not known: the copy shows the same one.
            if (!copiesInIsolation(inner) || (definition.isUnion && irIs<IrTypeString>(inner))) continue;
            std::string address = "(i32.add (local.get $copy) (i32.const " + str(slotNamed(layout, field.name).offset) + "))";
            body += cat({"    (local.set $value ", coerceWasm(cat({"(", wasmLoad(field.type), " ", address, ")"}), field.type, inner),
                         ")\n"});
            std::string copied = coerceWasm("(call $" + isolatedCopyName(inner) + " (local.get $value))", inner, field.type);
            body += cat({"    (", wasmStore(field.type), " ", address, " ", copied, ")\n"});
        }
        break;
    }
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
    const IrTypeNullable* erased = irAs<IrTypeNullable>(field.type);
    const IrTypeNullable* optional = irAs<IrTypeNullable>(field.ownershipType);
    // A `T?`.
    if (erased && irIs<IrTypeAny>(erased->inner) && optional && !type.args.empty()) return withArguments(definition, type, field.ownershipType);
    const IrTypeNamed* shape = irAs<IrTypeNamed>(field.ownershipType);
    return shape && !type.args.empty() && structs.count(shape->name) ? withArguments(definition, type, field.ownershipType) : field.type;
}

/** [of], as [definition] writes it, in a [type]: with its arguments put in for the type parameters. */
IrType WasmCodegen::withArguments(const IrTopLevelStruct& definition, const IrTypeNamed& type, const IrType& of) {
    std::function<IrType(const IrType&)> substitute = [&](const IrType& t) -> IrType {
        if (const IrTypeNullable* optional = irAs<IrTypeNullable>(t)) return make(arena, IrTypeNullable{substitute(optional->inner)});
        const IrTypeNamed* named = irAs<IrTypeNamed>(t);
        if (named == nullptr) return t;
        for (size_t i = 0; i < definition.typeParams.size(); i++) {
            if (definition.typeParams[i] == named->name) return i < type.args.size() ? type.args[i] : t;
        }
        std::vector<IrType> args;
        for (const IrType& a : named->args) args.push_back(substitute(a));
        return make(arena, IrTypeNamed{named->name, std::move(args), named->constArgs});
    };
    return substitute(of);
}

/**
 * What the elements of field [index] of [definition], a buffer (`T^`) or an
 * array, are in a [type], when they are something to destroy; none when they
 * are not, or it is not known here.
 */
std::optional<IrType> WasmCodegen::ownedElements(const IrTopLevelStruct& definition, size_t index, const IrTypeNamed& type) {
    const IrField& field = definition.fields[index];
    // A weak reference shares the block, and what is in it is not its own.
    if (!field.ownsValue || definition.isUnion || type.args.empty() || contains(type.name, "Weak")) return std::nullopt;
    const IrTypePointer* buffer = irAs<IrTypePointer>(field.type);
    const IrTypeArray* array = irAs<IrTypeArray>(field.type);
    const IrType& declared = field.ownershipType ? field.ownershipType : field.type;
    const IrTypePointer* declaredBuffer = irAs<IrTypePointer>(declared);
    const IrTypeArray* declaredArray = irAs<IrTypeArray>(declared);
    if (!(buffer && declaredBuffer) && !(array && declaredArray)) return std::nullopt;
    // An array whose slots are not erased destroys them itself (renderOwnershipDrop).
    const IrType& slot = buffer ? buffer->inner : array->element;
    const IrTypeNullable* erased = irAs<IrTypeNullable>(slot);
    if (array && !irIs<IrTypeAny>(erased ? erased->inner : slot)) return std::nullopt;
    IrType element = withArguments(definition, type, buffer ? declaredBuffer->inner : declaredArray->element);
    if (crossesInCell(element) && irIs<IrTypeAny>(slot)) return element;
    const IrTypeNullable* optional = irAs<IrTypeNullable>(element);
    return isOwnedBlock(optional ? optional->inner : element) ? std::optional<IrType>(element) : std::nullopt;
}

/** Whether a value of [type] has, itself or in a pack it owns, elements to tell its blocks of (ownedElements). */
bool WasmCodegen::knowsElements(const IrType& type, int32_t depth) {
    const IrTypeNamed* named = irAs<IrTypeNamed>(type);
    auto definition = named ? structDefinitions.find(named->name) : structDefinitions.end();
    if (definition == structDefinitions.end() || named->args.empty() || depth > 8) return false;
    for (size_t index = 0; index < definition->second->fields.size(); index++) {
        if (ownedElements(*definition->second, index, *named)) return true;
        const IrField& field = definition->second->fields[index];
        if (field.ownsValue && irIs<IrTypeNamed>(field.type) && knowsElements(heldFieldType(*definition->second, index, *named), depth + 1)) return true;
    }
    return false;
}

/**
 * [value], a pack of [type] generic code made or is about to fill, with each
 * block of elements it owns told what they are: `$__free` destroys them with
 * it, wherever that happens. Any other value is as it is.
 */
std::string WasmCodegen::knowingElements(const std::string& value, const IrType& type) {
    if (!knowsElements(type)) return value;
    usesAlloc = true;
    std::string name = "__azora_knows_" + str((long long)elementsTold.size());
    return "(call $" + elementsTold.getOrPut(shown(type), {name, type}).first + " " + value + ")";
}

/** The function knowingElements calls for a [rawType]: it answers with the pack it is given. */
std::string WasmCodegen::renderElementsTold(const std::string& name, const IrType& rawType) {
    const IrTypeNamed& type = irCast<IrTypeNamed>(rawType);
    const IrTopLevelStruct& definition = *structDefinitions.find(type.name)->second;
    std::string body = "  (func $" + name + " (param $self i32) (result i32)\n    (if (local.get $self) (then\n";
    for (size_t index = 0; index < definition.fields.size(); index++) {
        const IrField& field = definition.fields[index];
        std::string read = "(i32.load offset=" + str(slotNamed(layoutOf(type.name), field.name).offset) + " (local.get $self))";
        if (std::optional<IrType> element = ownedElements(definition, index, type)) {
            const IrTypePointer* buffer = irAs<IrTypePointer>(field.type);
            const IrType& slot = buffer ? buffer->inner : irCast<IrTypeArray>(field.type).element;
            int32_t kind = elementKind(*element, slot, buffer == nullptr);
            std::string mark = "(call $__holds " + read + " (i32.const " + str(kind) + "))";
            if (auto param = OwnershipCleanup::storedParameter(field.ownershipType, definition.typeParams)) {
                std::string drop = OwnershipCleanup::dropField(definition.typeParams[*param]);
                for (const IrField& f : definition.fields) {
                    if (f.name != drop) continue;
                    auto offset = slotNamed(layoutOf(type.name), drop).offset;
                    mark = "(if (i32.ne (i32.load offset=" + str(offset) + " (local.get $self)) (i32.const " +
                           str(OwnershipCleanup::BORROWED_SLOT) + ")) (then " + mark + "))";
                }
            }
            body += "      " + mark + "\n";
        } else if (field.ownsValue && irIs<IrTypeNamed>(field.type)) {
            IrType held = heldFieldType(definition, index, type);
            if (knowsElements(held)) body += "      (drop " + knowingElements(read, held) + ")\n";
        }
    }
    return body + "    ))\n    (local.get $self))\n";
}

/** The function that destroys every element of the block it is given, which are of [kind]. */
std::string WasmCodegen::renderElementsDrop(const ElementKind& kind) {
    std::string stride = str(wasmSize(kind.slot));
    std::string body = "  (func $__drop_elements_" + str(kind.index) + " (param $at i32) (local $end i32) (local $value i32)\n";
    if (kind.array) {
        body += "    (local.set $end (i32.add (i32.add (local.get $at) (i32.const 4)) (i32.mul (i32.load (local.get $at)) (i32.const " + stride + "))))\n";
        body += "    (local.set $at (i32.add (local.get $at) (i32.const 4)))\n";
    } else {
        // Every slot of the block, past those asked for too: `$__alloc_buffer` left them null.
        body += "    (local.set $end (i32.add (local.get $at) (call $__block_bytes (local.get $at))))\n";
    }
    body += "    (block $done (loop $items (br_if $done (i32.ge_u (local.get $at) (local.get $end)))\n";
    body += "      (local.set $value (i32.load (local.get $at)))\n";
    body += "      (i32.store (local.get $at) (i32.const 0))\n";
    body += "      (call $" + elementDrop(kind) + " (local.get $value))\n";
    body += "      (local.set $at (i32.add (local.get $at) (i32.const " + stride + ")))\n";
    return body + "      (br $items))))\n";
}

/** The function that destroys one element of [kind], given what its slot holds. */
std::string WasmCodegen::elementDrop(const ElementKind& kind) {
    if (crossesInCell(kind.element) && irIs<IrTypeAny>(kind.slot)) return "__free";
    const IrTypeNullable* optional = irAs<IrTypeNullable>(kind.element);
    return ownershipDropName(optional ? optional->inner : kind.element);
}

/** `$__drop_slots`: what each slot of the buffer [at] holds goes, as the drop descriptor of its type destroys it. */
std::string WasmCodegen::renderDescribedSlots() {
    std::string body = "  (func $__drop_slots (param $at i32) (param $descriptor i32) (local $end i32) (local $value i64)\n";
    // Null, or a type that owns nothing.
    body += "    (if (i32.or (i32.eqz (local.get $at)) (i32.le_s (local.get $descriptor) (i32.const 0))) (then (return)))\n";
    body += "    (local.set $end (i32.add (local.get $at) (call $__block_bytes (local.get $at))))\n";
    body += "    (block $done (loop $items (br_if $done (i32.ge_u (local.get $at) (local.get $end)))\n";
    body += "      (local.set $value (i64.load (local.get $at)))\n";
    body += "      (i64.store (local.get $at) (i64.const 0))\n";
    body += "      (if (i64.ne (local.get $value) (i64.const 0)) (then (call $__witness_drop (local.get $descriptor) " +
            presentNullable("(local.get $value)") + ")))\n";
    body += "      (local.set $at (i32.add (local.get $at) (i32.const " + str(WASM_ERASED_SLOT_BYTES) + ")))\n";
    return body + "      (br $items))))\n";
}

/**
 * `$__drop_elements`: the elements of the block [p], which are of the kind
 * numbered [kind], go. `$__replaced`: the element [old] of the buffer [p] goes,
 * [next] taking its place - unless it is put back there; a text that is came
 * with an owner of its own, and loses one.
 */
std::string WasmCodegen::renderElementsDispatch() {
    std::string body = "  (func $__drop_elements (param $kind i32) (param $p i32)\n";
    for (const auto& [_, kind] : elementKinds) {
        std::string index = str(kind.index);
        body += "    (if (i32.eq (local.get $kind) (i32.const " + index + ")) (then (call $__drop_elements_" + index + " (local.get $p)) (return)))\n";
    }
    body += "    )\n";
    body += "  (func $__replaced (param $p i32) (param $old i32) (param $next i32) (local $kind i32)\n";
    body += "    (if (i32.or (i32.eqz (local.get $old)) (i32.lt_u (local.get $p) (global.get $__free_lists))) (then (return)))\n";
    body += "    (if (i32.ne (i32.load (i32.sub (local.get $p) (i32.const 4))) (i32.const " + str(WASM_BLOCK_LIVE) + ")) (then (return)))\n";
    body += "    (local.set $kind (i32.load (i32.sub (local.get $p) (i32.const 8))))\n";
    body += "    (if (i32.eqz (i32.and (local.get $kind) (i32.const " + str(WASM_BLOCK_HOLDS) + "))) (then (return)))\n";
    body += "    (local.set $kind (i32.shr_u (local.get $kind) (i32.const 8)))\n";
    for (const auto& [_, kind] : elementKinds) {
        const IrTypeNullable* optional = irAs<IrTypeNullable>(kind.element);
        std::string drop = "(call $" + elementDrop(kind) + " (local.get $old))";
        if (!irIs<IrTypeString>(optional ? optional->inner : kind.element)) drop = "(if (i32.ne (local.get $old) (local.get $next)) (then " + drop + "))";
        body += "    (if (i32.eq (local.get $kind) (i32.const " + str(kind.index) + ")) (then " + drop + " (return)))\n";
    }
    return body + "    )\n";
}

std::string WasmCodegen::ownershipDropName(const IrType& type) {
    if (const auto* named = irAs<IrTypeNamed>(type); named && variantShapes.count(named->name)) {
        usesVariantDrop = true;
        return "__variant_drop";
    }
    if (irIs<IrTypeString>(type)) return "__free";
    std::string name = "__azora_drop_pack_" + str((long long)ownershipDrops.size());
    return ownershipDrops.getOrPut(shown(type), {name, type}).first;
}

/** The function that gives up one owner of what a closure captured, and frees it with the last. [type] is any closure's. */
std::string WasmCodegen::closureRelease(const IrType& type) { return ownershipDrops.getOrPut("closure environment", {CLOSURE_RELEASE, type}).first; }

std::string WasmCodegen::renderOwnershipDrop(const std::string& name, const IrType& rawType) {
    if (name == CLOSURE_RELEASE) {
        std::string body = "  (func $" + name + " (param $env i32) (local $refs i32)\n";
        body += "      (local.set $refs (i32.sub (i32.load (local.get $env)) (i32.const 1)))\n";
        body += "      (i32.store (local.get $env) (local.get $refs))\n";
        body += "      (if (i32.eqz (local.get $refs)) (then\n";
        for (size_t c = 0; c < closureFunctions.size(); c++) {
            ClosureFunction closure = closureFunctions[c];
            body += "        (if (i32.eq (i32.load offset=4 (local.get $env)) (i32.const " + str((long long)c) + ")) (then\n";
            for (size_t i = closure.captures.size(); i-- > 0;) {
                const ClosureCapture& capture = closure.captures[i];
                // A reference forwarded only to build a nested capture borrows the outer value.
                if (capture.byRef) continue;
                if (!wideOptional(capture.type) && !closure.lambda->valueCaptures.contains(capture.name) &&
                    !closure.lambda->captureInitializers.contains(capture.name)) continue;
                const IrTypeNullable* nullable = irAs<IrTypeNullable>(capture.type);
                IrType inner = nullable ? nullable->inner : capture.type;
                if (!isOwnedBlock(inner) && !wideOptional(capture.type)) continue;
                std::string drop = wideOptional(capture.type) ? "__free" : ownershipDropName(inner);
                body += "          (call $" + drop + " (i32.load offset=" + str(capture.offset) + " (local.get $env)))\n";
            }
            body += "        ))\n";
        }
        body += "        (call $__free (local.get $env))))\n  )\n";
        return body;
    }
    if (irIs<IrTypeFunction>(rawType)) {
        std::string body = "  (func $" + name + " (param $self i32)\n";
        body += "    (if (local.get $self) (then\n";
        body += "      (call $" + closureRelease(rawType) + " (i32.load offset=4 (local.get $self)))\n";
        body += "      (call $__free (local.get $self))))\n  )\n";
        return body;
    }
    if (const IrTypeArray* array = irAs<IrTypeArray>(rawType)) {
        const IrTypeNullable* nullable = irAs<IrTypeNullable>(array->element);
        IrType child = nullable ? nullable->inner : array->element;
        std::string body = "  (func $" + name + " (param $self i32) (local $i i32)\n";
        body += "    (if (local.get $self) (then\n";
        if (!array->lent && (isOwnedBlock(child) || wideOptional(array->element))) {
            std::string drop = wideOptional(array->element) ? "__free" : ownershipDropName(child);
            body += "      (local.set $i (i32.load (local.get $self)))\n";
            body += "      (block $end (loop $items (br_if $end (i32.eqz (local.get $i)))\n";
            body += "        (local.set $i (i32.sub (local.get $i) (i32.const 1)))\n";
            body += "        (call $" + drop +
                    " (i32.load (i32.add (local.get $self) (i32.add (i32.const 4) (i32.mul (local.get $i) " +
                    arrayStride("$self", array->element) + ")))))\n";
            body += "        (br $items)))\n";
            // A concrete view may have already dropped the elements of a described array.
            body += "      (i32.store (local.get $self) (i32.const 0))\n";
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
            bool cell = wideOptional(types[i]) || heldInCell(types[i]) || irIs<IrTypeAny>(types[i]);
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
        body += "    ))\n  )\n";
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
    if (knowsElements(rawType)) body += "      (drop " + knowingElements("(local.get $self)", rawType) + ")\n";
    if (hasDtor) body += "      (call $" + dtor + " (local.get $self))\n";
    for (size_t index = definition.fields.size(); index-- > 0;) {
        const IrField& field = definition.fields[index];
        if (!field.ownsValue) continue;
        IrType concrete = heldFieldType(definition, index, type);
        // A `T` this type leaves erased - the pack was built by generic code -
        // goes as the pack's drop descriptor for `T` describes it.
        const IrTypeNullable* slot = irAs<IrTypeNullable>(field.type);
        const IrTypeNullable* there = irAs<IrTypeNullable>(concrete);
        const IrType& present = there ? there->inner : concrete;
        const IrTypeNamed* unnamed = irAs<IrTypeNamed>(present);
        std::optional<size_t> stored = OwnershipCleanup::storedParameter(field.ownershipType, definition.typeParams);
        bool erased = stored && irIs<IrTypeAny>(slot ? slot->inner : field.type) &&
                      (irIs<IrTypeAny>(present) || (unnamed && unnamed->args.empty() && !declaredTypeNames.count(unnamed->name)));
        // What the pack's drop descriptor for the type parameter numbered [param] is read by; nothing when it has none.
        auto descriptorOf = [&](size_t param) -> std::string {
            std::string drop = OwnershipCleanup::dropField(definition.typeParams[param]);
            for (const IrField& f : definition.fields) {
                if (f.name != drop) continue;
                return cat({"(", wasmLoad(f.type), " (i32.add (local.get $self) (i32.const ", str(slotNamed(layoutOf(type.name), drop).offset), ")))"});
            }
            return "";
        };
        if (erased && functionParams.count("__witness_drop")) {
            if (std::string descriptor = descriptorOf(*stored); !descriptor.empty()) {
                std::string address = "(i32.add (local.get $self) (i32.const " + str(slotNamed(layoutOf(type.name), field.name).offset) + "))";
                std::string value = cat({"(", wasmLoad(field.type), " ", address, ")"});
                if (!slot) value = presentNullable(value);
                body += "      (call $__witness_drop " + descriptor + " " + value + ")\n";
                body += cat({"      (", wasmStore(field.type), " ", address, " ", wasmZero(field.type), ")\n"});
                continue;
            }
        }
        if (cellOf(concrete, field.type)) {
            // A 16-byte value in an erased slot: the cell the slot points at is the pack's.
            std::string address = "(i32.add (local.get $self) (i32.const " + str(slotNamed(layoutOf(type.name), field.name).offset) + "))";
            body += cat({"      (local.set $value (i32.wrap_i64 (i64.load ", address, ")))\n"});
            body += cat({"      (", wasmStore(field.type), " ", address, " ", wasmZero(field.type), ")\n"});
            body += "      (call $__free (local.get $value))\n";
            continue;
        }
        const IrTypeNullable* nullable = irAs<IrTypeNullable>(concrete);
        IrType inner = nullable ? nullable->inner : concrete;
        bool ownedBlock = isOwnedBlock(inner);
        bool ownedPointer = irIs<IrTypePointer>(inner) && !hasDtor && !contains(type.name, "Weak");
        if (!ownedBlock && !ownedPointer) continue;
        int32_t offset = slotNamed(layoutOf(type.name), field.name).offset;
        std::string address = "(i32.add (local.get $self) (i32.const " + str(offset) + "))";
        std::string read = cat({"(", wasmLoad(field.type), " ", address, ")"});
        std::string value = coerceWasm(read, field.type, concrete);
        body += "      (local.set $value " + value + ")\n";
        body += cat({"      (", wasmStore(field.type), " ", address, " ", wasmZero(field.type), ")\n"});
        // A buffer generic code allocated was not told what it holds: the pack's descriptor says it.
        const IrTypePointer* storage = irAs<IrTypePointer>(field.type);
        if (ownedPointer && storage && irIs<IrTypeAny>(storage->inner) && functionParams.count("__witness_drop") && !ownedElements(definition, index, type)) {
            std::optional<size_t> param = OwnershipCleanup::storedParameter(field.ownershipType, definition.typeParams);
            if (std::string descriptor = param ? descriptorOf(*param) : ""; !descriptor.empty()) {
                usesDescribedSlots = true;
                body += "      (call $__drop_slots (local.get $value) " + descriptor + ")\n";
            }
        }
        std::string drop = ownedBlock ? ownershipDropName(inner) : "__free";
        body += "      (call $" + drop + " (local.get $value))\n";
    }
    body += "      (call $__free (local.get $self))))\n  )\n";
    return body;
}

}  // namespace azora
