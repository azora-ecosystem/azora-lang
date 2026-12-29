// LlvmCodegen: calls (direct, indirect, foreign and builtin), argument slots,
// C callbacks, tuples, raw pointers, printing, and value-to-string conversion.
#include "backend/llvm_codegen.h"

#include <algorithm>

#include "backend/bit_ops.h"
#include "backend/native_abi.h"
#include "base/collections.h"
#include "base/failure.h"
#include "base/text.h"
#include "ir/mangling.h"
#include "ir/text_cleanup.h"

namespace azora {

namespace {

/** The width of an erased `Any` slot: a pointer, which any scalar's bits fit in. */
constexpr int32_t ERASED_SLOT_BYTES = 8;

/** True for an LLVM integer type name (`i1`, `i8`, `i32`, `i7` …). */
bool isLlvmInteger(const std::string& llvm) {
    if (llvm.size() < 2 || llvm[0] != 'i') return false;
    for (size_t i = 1; i < llvm.size(); i++) {
        if (llvm[i] < '0' || llvm[i] > '9') return false;
    }
    return true;
}

bool isIntegerOf(const IrType& type, int32_t bits, bool isSigned) {
    const IrTypeInteger* integer = irAs<IrTypeInteger>(type);
    return integer && integer->bits == bits && integer->isSigned == isSigned;
}

/**
 * What a tuple's slot for a component of [type] holds it as: what an erased
 * slot holds - an `Any` for a value it keeps in a cell, an `Any?` for such a
 * value's optional. Any other optional is held as itself, flag and all.
 */
IrType tupleStorage(LlvmCodegen& codegen, const IrType& type) {
    if (const IrTypeNullable* optional = irAs<IrTypeNullable>(type)) {
        bool cell = codegen.isFlagged(type) && LlvmCodegen::heldInCell(codegen.nullableInner(*optional), IrTypes::any());
        return cell ? IrType(make(codegen.arena, IrTypeNullable{IrTypes::any()})) : type;
    }
    return LlvmCodegen::heldInCell(type, IrTypes::any()) ? IrTypes::any() : type;
}

}  // namespace

/** Frees the temporaries made since there were [mark] of them, once what was read from them is held. */
void LlvmCodegen::releaseTemporaries(size_t mark) {
    while (pendingTemporaries.size() > mark) {
        auto [value, type] = pendingTemporaries.back();
        pendingTemporaries.pop_back();
        unlessReturned.erase(value);
        if (freeLentText(value)) continue;
        std::string raw = value;
        if (mapType(type) != "i8*") {
            raw = nextTmp();
            emit("  " + raw + " = bitcast " + mapType(type) + " " + value + " to i8*");
        }
        usesAllocatorRuntime = true;
        emit("  call void @__azora_free(i8* " + raw + ")");
    }
}

/** [text] with one owner more: a name of its own for the same address, so that freeing the one is not taken for freeing the other. */
std::string LlvmCodegen::keptText(const std::string& text) {
    usesTextKeep = true;
    std::string kept = nextTmp();
    emit("  " + kept + " = call i8* @__azora_text_keep(i8* " + text + ")");
    return kept;
}

/** Frees [value] when it is a text lent to an operation, which is done with it. */
bool LlvmCodegen::freeLentText(const std::string& value) {
    auto lent = lentTexts.find(value);
    if (lent == lentTexts.end()) return false;
    lentTexts.erase(lent);
    freeBuilt(value);
    return true;
}

/** Frees the texts lent since there were [mark] temporaries, and leaves the others for later. */
void LlvmCodegen::releaseTexts(size_t mark) {
    for (size_t k = pendingTemporaries.size(); k-- > mark;) {
        if (freeLentText(pendingTemporaries[k].first)) pendingTemporaries.erase(pendingTemporaries.begin() + (std::ptrdiff_t)k);
    }
}

/**
 * Lowers a call, checking the error slot when the callee can fail, and frees
 * the temporaries lent to it once it returns.
 */
std::string LlvmCodegen::emitCall(const IrExprCall& expr) {
    if (expr.name == Intrinsics::NULL_COALESCE) return emitNullCoalesce(expr);
    if (Intrinsics::isSimd(expr.name)) return emitVectorCall(expr);
    if (expr.name == Intrinsics::BIT_CAST) return emitBitCast(expr);
    // `a?.b` reaches only the interpreter so far.
    if (expr.name == "__safeMember") fail("LLVM cannot lower '?.' (safe member access) yet");
    if (expr.name == "__temporary" || expr.name == "__temporaryUnlessReturned") {
        std::string value = emitExpr(single(expr.args));
        pendingTemporaries.emplace_back(value, expr.type);
        if (expr.name == "__temporaryUnlessReturned") unlessReturned.insert(value);
        return value;
    }
    if (expr.name == "__held") return emitHeld(expr);
    if (expr.name == TextCleanup::LENT_TEXT) {
        std::string value = emitExpr(single(expr.args));
        pendingTemporaries.emplace_back(value, expr.type);
        lentTexts.insert(value);
        return value;
    }
    if (expr.name == TextCleanup::COPY_TEXT) {
        usesStrCopy = true;
        std::string text = emitExpr(expr.args.at(0));
        std::string copy = nextTmp();
        emit("  " + copy + " = call i8* @__azora_str_copy(i8* " + text + ")");
        return copy;
    }
    if (expr.name == TextCleanup::KEEP_TEXT) {
        const IrExpr& value = single(expr.args);
        if (!is<IrExprMember>(value) && !is<IrExprIndex>(value) && !is<IrExprTupleAccess>(value)) return keptText(emitExpr(value));
        keepRead = true;
        return emitExpr(value);
    }
    if (expr.name == "__cellResult") {
        const IrExprCall* inner = as<IrExprCall>(single(expr.args));
        if (!inner) fail("'__cellResult' wraps a call");
        cellResultPending = true;
        return emitCall(*inner);
    }
    // `__witness_drop` giving up the heap cell a 16-byte value (the call's
    // type) crossed an erased slot in; a null slot holds none.
    if (expr.name == "__dropCell") {
        const IrExpr& slot = single(expr.args);
        std::string value = emitExpr(slot);
        IrType type = typeOf(slot);
        if (const IrTypeNullable* n = irAs<IrTypeNullable>(type); n && isFlagged(type)) value = heldValue(value, *n);
        usesAllocatorRuntime = true;
        emit("  call void @__azora_free(i8* " + value + ")");
        return "0";
    }
    // How an array keeps values of the type the argument, which nothing reads, stands for.
    if (expr.name == "__elementBytes") return str(elementBytes(typeOf(single(expr.args))));
    bool ownsCell = std::exchange(cellResultPending, false);
    size_t mark = pendingTemporaries.size();
    lastPhysicalResult.clear();
    std::string result = emitCallValue(expr);
    // The cell a 16-byte result came in, which the call has read and the
    // caller now owns (`__cellResult`).
    std::string cell = ownsCell && !lastPhysicalResult.empty() ? resultCell(lastPhysicalResult, lastPhysicalType) : "";
    lastPhysicalResult.clear();
    // The callee is done with a text it was lent, whether it failed or not.
    releaseTexts(mark);
    if (failableFunctions.count(expr.name)) emitErrorCheck();
    if (pendingTemporaries.size() > mark) {
        std::vector<std::pair<std::string, IrType>> lent(pendingTemporaries.begin() + (std::ptrdiff_t)mark, pendingTemporaries.end());
        // One of the arguments at most is what the call handed back: a text may be two of them, with an owner for each.
        std::string returned;
        size_t mayReturn = (size_t)std::count_if(lent.begin(), lent.end(), [&](const auto& given) { return unlessReturned.count(given.first) != 0; });
        for (size_t k = lent.size(); k-- > 0;) {
            const auto& [value, type] = lent[k];
            std::string raw = value;
            if (isErasedSlot(type) && isFlagged(type)) {
                raw = resultCell(value, type);
            } else if (mapType(type) != "i8*") {
                raw = nextTmp();
                emit("  " + raw + " = bitcast " + mapType(type) + " " + value + " to i8*");
            }
            usesAllocatorRuntime = true;
            std::string resultType = mapType(expr.type);
            if (unlessReturned.count(value) && (endsWith(resultType, "*") || !cell.empty())) {
                // Kept when it is what the call handed back; freed otherwise.
                if (returned.empty()) {
                    returned = cell.empty() ? result : cell;
                    if (cell.empty() && resultType != "i8*") {
                        returned = nextTmp();
                        emit("  " + returned + " = bitcast " + resultType + " " + result + " to i8*");
                    }
                }
                std::string same = nextTmp();
                std::string freeLabel = nextLabel("temp_free");
                std::string keptLabel = nextLabel("temp_kept");
                emit("  " + same + " = icmp eq i8* " + raw + ", " + returned);
                emitTerminator("  br i1 " + same + ", label %" + keptLabel + ", label %" + freeLabel);
                startBlock(freeLabel);
                emit("  call void @__azora_free(i8* " + raw + ")");
                emitTerminator("  br label %" + keptLabel);
                startBlock(keptLabel);
                if (--mayReturn > 0) {
                    std::string others = nextTmp();
                    emit("  " + others + " = select i1 " + same + ", i8* null, i8* " + returned);
                    returned = others;
                }
            } else {
                emit("  call void @__azora_free(i8* " + raw + ")");
            }
            unlessReturned.erase(value);
        }
        pendingTemporaries.resize(mark);
    }
    if (!cell.empty()) {
        usesAllocatorRuntime = true;
        emit("  call void @__azora_free(i8* " + cell + ")");
    }
    // Unit is a first-class singleton whose native representation is zero; a
    // Nothing call cannot continue.
    if (irIs<IrTypeUnit>(expr.type)) return "0";
    if (irIs<IrTypeNothing>(expr.type)) {
        emitTerminator("  unreachable");
        return "0";
    }
    return result;
}

/**
 * The cell inside [raw], a result of erased type [physical]: the slot itself,
 * or an optional's slot when it holds one; empty when [physical] holds no cell.
 */
std::string LlvmCodegen::resultCell(const std::string& raw, const IrType& physical) {
    if (irIs<IrTypeAny>(physical)) return raw;
    const IrTypeNullable* nullable = irAs<IrTypeNullable>(physical);
    if (!nullable || !irIs<IrTypeAny>(nullableInner(*nullable))) return "";
    std::string type = mapType(physical);
    if (type == "i8*") return raw;
    std::string pointer = nextTmp();
    std::string present = nextTmp();
    std::string cell = nextTmp();
    emit("  " + pointer + " = extractvalue " + type + " " + raw + ", 0");
    emit("  " + present + " = extractvalue " + type + " " + raw + ", 1");
    emit("  " + cell + " = select i1 " + present + ", i8* " + pointer + ", i8* null");
    return cell;
}

/**
 * A call through a `foreign (…) -> R` address: the C ABI, no environment. Only
 * integers, floating point, Bool, String (a borrowed C string) and raw
 * pointers cross.
 */
std::string LlvmCodegen::emitForeignCall(const IrExprCall& expr, const IrTypeFunction& type) {
    auto foreign = [](const IrType& t) {
        const IrTypeFunction* f = irAs<IrTypeFunction>(t);
        return IrTypes::isInteger(t) || IrTypes::isFloat(t) || irIs<IrTypeBool>(t) || irIs<IrTypeString>(t) || irIs<IrTypePointer>(t) ||
               (f && f->isForeign);
    };
    for (const IrType& p : type.params) {
        if (!foreign(p)) fail("a foreign function cannot take " + toString(p) + "; pass integers, floating point, Bool, String or pointers");
    }
    if (!irIs<IrTypeUnit>(type.ret) && !foreign(type.ret)) fail("a foreign function cannot return " + toString(type.ret));
    if (!expr.receiver) failWith(FailureKind::NullPointer, "");
    std::string address = emitExpr(expr.receiver);
    std::string returns = irIs<IrTypeUnit>(type.ret) ? "void" : mapType(type.ret);
    std::string params;
    for (size_t i = 0; i < type.params.size(); i++) {
        if (i > 0) params += ", ";
        params += mapType(type.params[i]);
    }
    std::string signature = returns + " (" + params + ")";
    std::string function = nextTmp();
    emit("  " + function + " = bitcast i8* " + address + " to " + signature + "*");
    std::string args;
    for (size_t index = 0; index < expr.args.size(); index++) {
        const IrExpr& argument = expr.args[index];
        const IrType& expected = at(type.params, (int64_t)index);
        std::string mapped = mapType(expected);
        std::string value = emitExpr(argument);
        std::string coerced = coerceNumeric(value, typeOf(argument), expected);
        if (index > 0) args += ", ";
        args += mapped + " " + coerced;
    }
    if (returns == "void") {
        emit("  call void " + function + "(" + args + ")");
        return "void";
    }
    std::string result = nextTmp();
    emit("  " + result + " = call " + returns + " " + function + "(" + args + ")");
    return irIs<IrTypeString>(type.ret) ? ownForeignString(result, "function value") : result;
}

std::string LlvmCodegen::emitCallValue(const IrExprCall& expr) {
    if (expr.receiver) {
        IrType receiverType = typeOf(expr.receiver);
        const IrTypeFunction* functionType = irAs<IrTypeFunction>(receiverType);
        if (!functionType) fail("indirect call receiver is not a callable type");
        if (functionType->isForeign) return emitForeignCall(expr, *functionType);
        std::string closure = emitExpr(expr.receiver);
        std::string fnField = nextTmp();
        std::string envField = nextTmp();
        std::string erasedFn = nextTmp();
        std::string environment = nextTmp();
        std::string functionPointer = nextTmp();
        emit("  " + fnField + " = getelementptr %azora.closure, %azora.closure* " + closure + ", i32 0, i32 0");
        emit("  " + envField + " = getelementptr %azora.closure, %azora.closure* " + closure + ", i32 0, i32 1");
        emit("  " + erasedFn + " = load i8*, i8** " + fnField);
        emit("  " + environment + " = load i8*, i8** " + envField);
        std::string signature = closureFunctionType(*functionType);
        emit("  " + functionPointer + " = bitcast i8* " + erasedFn + " to " + signature + "*");
        std::vector<IrType> expected = functionType->params;
        expected.insert(expected.end(), functionType->receivers.begin(), functionType->receivers.end());
        std::string callArgs = "i8* " + environment;
        std::vector<std::function<void()>> writeBacks;
        for (size_t index = 0; index < expr.args.size(); index++) {
            const IrExpr& argument = expr.args[index];
            IrType type = index < expected.size() ? expected[index] : typeOf(argument);
            if (index < expected.size() && lendsPlace(*functionType, (int32_t)index)) {
                callArgs += ", " + mapType(type) + "* " + emitLentToClosure(argument, type, writeBacks);
                continue;
            }
            bool viewed = seenThroughView(typeOf(argument), type) || viewedInBranches(argument, type);
            std::string value = emitArgumentOf(argument, type, viewed && specViews.closuresLookOnly((int32_t)index));
            callArgs += ", " + mapType(type) + " " + value;
        }
        if (expr.keepsCallee) {
            closureLifetimeHelpers();
            emit("  call void @__azora_closure_env_retain(i8* " + environment + ")");
        }
        auto done = [&] {
            if (expr.keepsCallee) emit("  call void @__azora_closure_env_release(i8* " + environment + ")");
        };
        if (irIs<IrTypeUnit>(expr.type) || irIs<IrTypeNothing>(expr.type)) {
            emit("  call void " + functionPointer + "(" + callArgs + ")");
            done();
            for (size_t k = writeBacks.size(); k-- > 0;) writeBacks[k]();
            return "void";
        }
        std::string result = nextTmp();
        emit("  " + result + " = call " + mapType(expr.type) + " " + functionPointer + "(" + callArgs + ")");
        done();
        for (size_t k = writeBacks.size(); k-- > 0;) writeBacks[k]();
        return result;
    }
    // `x is Variant` lowers to `@__isCheck(slot, "Variant")`: the helper (and strcmp) must be emitted.
    if (expr.name == "__isCheck") {
        if (isSpecValue(typeOf(at(expr.args, 0)))) return emitSpecIsCheck(expr);
        // Only a variant enum's value begins with the name it is asked for.
        const IrTypeNamed* asked = irAs<IrTypeNamed>(typeOf(at(expr.args, 0)));
        if (!irIs<IrTypeVariant>(typeOf(at(expr.args, 0))) && (!asked || structDefs.contains(asked->name))) {
            fail("LLVM cannot tell whether an 'Any' is a " + cast<IrExprStringLiteral>(expr.args.back()).value + " yet: "
                 "nothing in an 'Any' that was stored says what it holds; ask where its type is known, or keep it as a 'variant enum' or behind a 'spec'");
        }
        usesIsCheck = true;
        usesStrcmp = true;
    }
    // Compiler string/array intrinsics are defined as runtime helpers, keyed by
    // the bare name and emitted under the symbol the call used.
    if (!emittedFunctions.count(expr.name)) {
        if (std::optional<std::string> intrinsic = stringIntrinsicOf(expr.name)) neededIntrinsics.set(*intrinsic, expr.name);
    }
    std::optional<std::string> atomic;
    for (const char* name : {"_atomicLoad", "_atomicStore", "_atomicAdd", "_atomicCas"}) {
        if (callDenotesBuiltin(expr.name, name)) {
            atomic = name;
            break;
        }
    }
    if (atomic) {
        std::string raw = emitExpr(at(expr.args, 0));
        std::string word = nextTmp();
        emit("  " + word + " = bitcast i8* " + raw + " to i32*");
        if (*atomic == "_atomicStore") {
            std::string value = emitExpr(at(expr.args, 1));
            emit("  store atomic i32 " + value + ", i32* " + word + " seq_cst, align 4");
            return "void";
        }
        if (*atomic == "_atomicLoad") {
            std::string loaded = nextTmp();
            emit("  " + loaded + " = load atomic i32, i32* " + word + " seq_cst, align 4");
            return loaded;
        }
        if (*atomic == "_atomicAdd") {
            std::string value = emitExpr(at(expr.args, 1));
            std::string added = nextTmp();
            emit("  " + added + " = atomicrmw add i32* " + word + ", i32 " + value + " seq_cst");
            return added;
        }
        std::string expected = emitExpr(at(expr.args, 1));
        std::string replacement = emitExpr(at(expr.args, 2));
        std::string pair = nextTmp();
        emit("  " + pair + " = cmpxchg i32* " + word + ", i32 " + expected + ", i32 " + replacement + " seq_cst seq_cst");
        std::string swapped = nextTmp();
        emit("  " + swapped + " = extractvalue { i32, i1 } " + pair + ", 1");
        return swapped;
    }
    // `Array::fill<T>(count)` allocates `[ i64 length, T×count ]`, every slot
    // holding the element's default. In generic code the second argument
    // tells how the array keeps its elements (elementBytes).
    if (callDenotesBuiltin(expr.name, "Array_fill") && expr.args.size() == 2) {
        std::string count = emitExpr(expr.args[0]);
        std::string kept = emitExpr(expr.args[1]);
        usesArrayFill = true;
        usesAllocatorRuntime = true;
        std::string made = nextTmp();
        emit("  " + made + " = call i8* @__azora_array_fill(i32 " + count + ", i32 " + kept + ", void (i8*, i64)* @" + ownedArrayDrop() + ")");
        return made;
    }
    if (callDenotesBuiltin(expr.name, "Array_fill")) {
        const IrTypeArray* arrayType = irAs<IrTypeArray>(expr.type);
        IrType elemType = arrayType ? arrayType->element : IrTypes::any();
        int32_t inPlace = inlineBytes(elemType);
        int32_t elemSize = inPlace > 0 ? inPlace : sizeOfScalar(elemType);
        std::string count = emitExpr(at(expr.args, 0));
        std::string count64 = nextTmp();
        emit("  " + count64 + " = sext i32 " + count + " to i64");
        std::string bytes = nextTmp();
        emit("  " + bytes + " = mul i64 " + count64 + ", " + str(elemSize));
        std::string total = nextTmp();
        emit("  " + total + " = add i64 " + bytes + ", 8");
        std::string raw = emitHeapAlloc(total);
        std::string lenPtr = nextTmp();
        emit("  " + lenPtr + " = bitcast i8* " + raw + " to i64*");
        emit("  store i64 " + count64 + ", i64* " + lenPtr);
        usesMemset = true;
        std::string data = nextTmp();
        emit("  " + data + " = getelementptr i8, i8* " + raw + ", i64 8");
        std::string zeroed = nextTmp();
        emit("  " + zeroed + " = call i8* @memset(i8* " + data + ", i32 0, i64 " + bytes + ")");
        if (inPlace > 0) emitElementWidth(raw, str(inPlace));
        else registerArrayDrop(raw, elemType);
        return raw;
    }
    if (callDenotesBuiltin(expr.name, "println")) return emitPrintln(expr);
    if (callDenotesBuiltin(expr.name, "print")) return emitPrintln(expr, false);
    if (expr.name == "async") {
        const IrExprLambda* lambda = expr.args.size() == 1 ? as<IrExprLambda>(expr.args[0]) : nullptr;
        if (!lambda) fail("LLVM async lowering requires a task block");
        const IrTypeTask* task = irAs<IrTypeTask>(expr.type);
        IrType resultType = task ? task->result : IrTypes::any();
        return emitLambdaTaskSpawn(*lambda, resultType, "async");
    }
    if (expr.name == "__delay") {
        // `delay ms`: libc sleeps in microseconds.
        usesUsleep = true;
        const IrExpr& argument = single(expr.args);
        std::string value = emitExpr(argument);
        std::string ms = coerceNumeric(value, typeOf(single(expr.args)), IrTypes::intType());
        std::string micros = nextTmp();
        emit("  " + micros + " = mul i32 " + ms + ", 1000");
        // The status is unused, but every unnamed result is numbered, so it is bound.
        std::string status = nextTmp();
        emit("  " + status + " = call i32 @usleep(i32 " + micros + ")");
        return "void";
    }
    if (expr.name == "__isolated") return emitIsolatedCopy(single(expr.args));
    // An array's own block, whose slots hold what the first's do.
    if (expr.name == "__blockCopy") {
        const IrExpr& array = single(expr.args);
        std::string value = emitExpr(array);
        if (const IrTypePointer* pointer = irAs<IrTypePointer>(typeOf(array))) return emitBlockLike(value, pointer->slot(), true);
        const IrType& element = irCast<IrTypeArray>(typeOf(array)).element;
        std::string copy = isolatedArrayCopy(value, element, false);
        // What a type parameter's values are destroyed by, only the first array says.
        if (irIs<IrTypeAny>(element)) inheritPointerDrop(copy, value);
        return copy;
    }
    // A block with as many slots as the pointer's, which knows what they hold; they are empty.
    if (expr.name == "__blockLike") {
        const IrExpr& pointer = single(expr.args);
        return emitBlockLike(emitExpr(pointer), irCast<IrTypePointer>(typeOf(pointer)).slot(), false);
    }
    // How many slots the block behind a pointer was made with.
    if (expr.name == "__blockSlots") {
        std::string slots = nextTmp();
        emit("  " + slots + " = trunc i64 " + emitBlockSlots(emitExpr(single(expr.args))) + " to i32");
        return slots;
    }
    if (expr.name == "__inject") return emitInject(expr);
    if (expr.name == "__panic") {
        // Report and stop: the message is printed before the abort.
        usesPuts = true;
        usesAbort = true;
        std::string message = emitExpr(single(expr.args));
        std::string printed = nextTmp();
        emit("  " + printed + " = call i32 @puts(i8* " + message + ")");
        emit("  call void @__azora_abort()");
        return "void";
    }
    if (expr.name == "__alloc") return emitPointerAlloc(single(expr.args), expr.type);
    if (expr.name == "__allocBuffer") return emitPointerBufferAlloc(expr);
    if (expr.name == "__ptrAdd" || expr.name == "__ptrSub" || expr.name == "__ptrDiff") {
        const IrExpr& base = at(expr.args, 0);
        const IrExpr& other = at(expr.args, 1);
        std::string stride = str(sizeOfScalar(irCast<IrTypePointer>(typeOf(base)).slot()));
        std::string pointer = emitExpr(base);
        std::string value = emitExpr(other);
        std::string bytes = nextTmp(), result = nextTmp();
        if (expr.name == "__ptrDiff") {
            std::string left = nextTmp(), right = nextTmp(), slots = nextTmp();
            emit("  " + left + " = ptrtoint i8* " + pointer + " to i64");
            emit("  " + right + " = ptrtoint i8* " + value + " to i64");
            emit("  " + bytes + " = sub i64 " + left + ", " + right);
            emit("  " + slots + " = sdiv i64 " + bytes + ", " + stride);
            emit("  " + result + " = trunc i64 " + slots + " to i32");
        } else {
            std::string index = coerceNumeric(value, typeOf(other), IrTypes::intType());
            std::string wide = widenToI64(index, IrTypes::intType());
            emit("  " + bytes + " = mul i64 " + wide + ", " + (expr.name == "__ptrSub" ? "-" : "") + stride);
            emit("  " + result + " = getelementptr i8, i8* " + pointer + ", i64 " + bytes);
        }
        return result;
    }
    if (expr.name == "__deref") return emitPointerDeref(single(expr.args), expr.type);
    if (expr.name == "__derefAssign") {
        emitPointerAssign(at(expr.args, 0), at(expr.args, 1));
        return "void";
    }
    std::optional<std::string> owningFactory;
    for (const char* name : {"sharedOf", "syncSharedOf", "uniqueOf"}) {
        if (callDenotesBuiltin(expr.name, name)) {
            owningFactory = name;
            break;
        }
    }
    if (owningFactory && expr.args.size() == 1 && irIs<IrTypeNamed>(expr.type)) {
        // These factories retain T only at their call site: allocate there so
        // the drop descriptor survives their erased ABI.
        const IrTypeNamed& named = irCast<IrTypeNamed>(expr.type);
        const IrExpr& value = expr.args[0];
        IrExpr pointer = make(arena, IrExprCall{"__alloc", {value}, make(arena, IrTypePointer{typeOf(value), true}), {}});
        std::vector<IrExpr> args;
        if (*owningFactory == "uniqueOf") {
            args = {pointer, make(arena, IrExprBoolLiteral{true})};
        } else {
            IrExpr one = make(arena, IrExprIntLiteral{1, IrTypes::intType(), std::nullopt});
            IrExpr count = make(arena, IrExprCall{"__alloc", {one}, make(arena, IrTypePointer{IrTypes::intType(), true}), {}});
            args = {pointer, count, make(arena, IrExprIntLiteral{1, IrTypes::intType(), std::nullopt})};
        }
        const IrTopLevelStruct* const* def = structDefs.get(named.name);
        if (!def) failWith(FailureKind::NoSuchElement, "Key " + named.name + " is missing in the map.");
        std::vector<std::string> fields;
        for (size_t i = 0; i < (*def)->fields.size() && i < args.size(); i++) fields.push_back((*def)->fields[i].name);
        IrExprStructCtor* ctor = make(arena, IrExprStructCtor{named.name, std::move(fields), std::move(args), expr.type});
        return emitStructCtor(*ctor);
    }
    if (expr.name == "__lift") return emitLiftedElement(cast<IrExprIndex>(single(expr.args)));
    if (expr.name == "__take") {
        // What was taken out of a value made only for that outlives it.
        size_t mark = pendingTemporaries.size();
        if (const IrExprVar* v = as<IrExprVar>(single(expr.args))) ensureLazyInitialized(v->name);
        std::string taken = emitOwnershipTake(single(expr.args));
        releaseTemporaries(mark);
        return taken;
    }
    if (expr.name == TextCleanup::FREE_TEXT) {
        // A variable is left without one: its block's end and the function's may both come here.
        const IrExpr& text = single(expr.args);
        freeBuilt(is<IrExprVar>(text) ? emitOwnershipTake(text) : emitExpr(text));
        return "void";
    }
    if (expr.name == "__replace") return emitReplace(expr);
    if (expr.name == "__purge") {
        const IrExpr& value = single(expr.args);
        if (isPlacedField(value)) return "void";
        IrType type = typeOf(value);
        const IrTypeNullable* nullable = irAs<IrTypeNullable>(type);
        IrType inner = nullable ? nullable->inner : type;
        // What is erased is a caught error: a block, or the name of a case without data, which is a constant.
        if (!irIs<IrTypePointer>(inner) && !isOwnedBlock(inner) && !irIs<IrTypeAny>(inner)) fail("purge of " + toString(type) + " is not supported by the LLVM target");
        std::string emitted = emitOwnershipTake(value);
        std::string raw = emitted;
        if (mapType(type) != "i8*") {
            raw = nextTmp();
            emit("  " + raw + " = bitcast " + mapType(type) + " " + emitted + " to i8*");
        }
        usesAllocatorRuntime = true;
        if (const IrExprMember* buffer = as<IrExprMember>(value)) dropSlots(*buffer, raw);
        // Without a drop to look up, a block that never leaves its function is no block at all once LLVM has seen it.
        emit("  call void @" + std::string(ownsNothing(type) ? "__azora_release" : "__azora_free") + "(i8* " + raw + ")");
        return "void";
    }
    if (callDenotesBuiltin(expr.name, "concurrency_cancel")) {
        // pthread cancellation bypasses destructors and can return a sentinel where an allocation is expected.
        fail("LLVM task cancellation is not supported until cancellation-safe ownership cleanup is implemented");
    }

    // Coerce arguments to the callee's declared parameter types.
    auto declaredIt = funcParamTypes.find(expr.name);
    const std::vector<IrType>* declared = declaredIt == funcParamTypes.end() ? nullptr : &declaredIt->second;
    // `toString(x)` renders as interpolation does; an erased value carries no type to render it by.
    if (callDenotesBuiltin(expr.name, "toString") && expr.args.size() == 1) {
        const IrExpr& value = expr.args[0];
        if (irIs<IrTypeAny>(typeOf(value))) fail("LLVM cannot convert an erased value to a String yet");
        return stringify(value);
    }
    if (!declared && localVars.count(expr.name)) fail("LLVM cannot call the function value '" + expr.name + "' this way yet");
    // Compiler-provided bridges keep their internal aggregate ABI; only
    // externally linked calls are checked against the C ABI.
    const IrTopLevelExtern* native = nullptr;
    if (auto found = nativeExterns.find(expr.name); found != nativeExterns.end()) {
        const IrTopLevelExtern* candidate = found->second;
        if (!stringIntrinsicOf(candidate->name) && !mathIntrinsicOf(*candidate) && !bitOpOf(*candidate) && !osIntrinsicBody(*candidate)) native = candidate;
    }
    if (native) NativeAbi::checkSignature(*native);
    // `sin`, `exp` and the rest of the correctly rounded functions call the
    // routine every backend runs rather than libm, whatever the bridge's name.
    std::string callee = expr.name;
    if (auto found = nativeExterns.find(expr.name); found != nativeExterns.end()) {
        if (std::optional<RoundedMath::Function> rounded = roundedMathOf(*found->second)) {
            callee = std::string("rm.") + RoundedMath::nameOf(*rounded);
        }
    }
    OrderedSet<int32_t> bySlot;
    if (!native) {
        if (auto it = slotParams.find(expr.name); it != slotParams.end()) bySlot = it->second;
    }
    std::vector<std::function<void()>> writeBacks;
    size_t owners = constructionOwners.size();
    std::string args;
    for (size_t i = 0; i < expr.args.size(); i++) {
        const IrExpr& arg = expr.args[i];
        IrType argType = typeOf(arg);
        IrType paramType = declared && i < declared->size() ? (*declared)[i] : argType;
        std::string piece;
        const IrTypeFunction* function = irAs<IrTypeFunction>(paramType);
        if (native && function && isClosure(paramType)) {
            std::string type = nativeType(paramType);
            std::string callback = emitNativeCallback(arg, *function);
            piece = type + " " + callback;
        } else if (bySlot.contains((int32_t)i)) {
            std::string type = mapType(paramType);
            std::string slot = asArgument(expr.name, (int32_t)i, [&] { return emitArgumentSlot(arg, paramType, writeBacks); });
            piece = type + "* " + slot;
        } else if (!native && viewedInBranches(arg, paramType) && specViews.looksOnly(expr.name, (int32_t)i)) {
            piece = mapType(paramType) + " " + emitArgumentOf(arg, paramType, true);
        } else {
            // A pack seen through a spec at an erased parameter is that spec's argument, then erased.
            const IrExprNumCast* view = viewAtErased(arg, paramType);
            const IrExpr& given = view ? view->value : arg;
            IrType givenType = typeOf(given);
            std::string emitted = emitExpr(given);
            if (expr.transfersAt(i) && endsWith(mapType(givenType), "*")) constructionOwners.emplace_back(emitted, givenType);
            if (!native && inlineBytes(givenType) > 0 && throughElement(given) &&
                std::any_of(expr.args.begin() + (std::ptrdiff_t)i + 1, expr.args.end(), [this](const IrExpr& e) { return runsCode(e); })) {
                // Lent as it is now: an argument after it may move the array it stands in.
                std::string pointer = mapType(givenType);
                std::string pack = pointer.substr(0, pointer.size() - 1);
                std::string slot = emitEntrySlot(pack);
                std::string contents = nextTmp();
                emit("  " + contents + " = load " + pack + ", " + pointer + " " + emitted);
                emit("  store " + pack + " " + contents + ", " + pointer + " " + slot);
                emitted = slot;
            }
            // Who only looks at a value neither frees it nor puts anything else in it: it needs no drop for that.
            auto shared = sharedParams.find(expr.name);
            bool looked = shared != sharedParams.end() && shared->second.contains((int32_t)i);
            if (!native && !looked) qualifyConcreteOwnership(emitted, givenType);
            std::string value = asArgument(expr.name, (int32_t)i, [&] {
                bool looksOnly = !native && specViews.looksOnly(expr.name, (int32_t)i);
                if (!view) return emitArgument(emitted, argType, paramType, looksOnly);
                return coerceNumeric(emitArgument(emitted, givenType, view->type, looksOnly), view->type, paramType);
            });
            piece = (native ? nativeParameterType(paramType) : mapType(paramType)) + " " + value;
        }
        if (i > 0) args += ", ";
        args += piece;
    }
    constructionOwners.resize(owners);
    auto returnIt = funcReturnTypes.find(expr.name);
    IrType physicalReturn = returnIt == funcReturnTypes.end() ? expr.type : returnIt->second;
    std::string retType = native ? nativeReturnType(physicalReturn) : mapType(physicalReturn);
    if (irIs<IrTypeUnit>(expr.type) || irIs<IrTypeNothing>(expr.type)) {
        emit("  call void @" + callee + "(" + args + ")");
        for (size_t k = writeBacks.size(); k-- > 0;) writeBacks[k]();
        return "void";
    }
    std::string tmp = nextTmp();
    emit("  " + tmp + " = call " + retType + " @" + callee + "(" + args + ")");
    lastPhysicalResult = native ? "" : tmp;
    lastPhysicalType = physicalReturn;
    for (size_t k = writeBacks.size(); k-- > 0;) writeBacks[k]();
    if (irIs<IrTypeTask>(expr.type)) emitTaskScopeAttach(tmp);
    if (native && irIs<IrTypeString>(physicalReturn)) return ownForeignString(tmp, expr.name);
    std::string result = coerceNumeric(tmp, physicalReturn, expr.type);
    if (!native) qualifyConcreteOwnership(result, expr.type);
    return result;
}

/**
 * `__held(local, value)`: [value], kept in the statement's own local, which
 * frees it when the statement is done. One the local holds already is of an
 * earlier turn of the loop, and goes first.
 */
std::string LlvmCodegen::emitHeld(const IrExprCall& expr) {
    const IrExprVar& place = cast<IrExprVar>(expr.args[0]);
    IrType valueType = typeOf(expr.args[1]);
    std::string emitted = emitExpr(expr.args[1]);
    std::string stored = coerceNumeric(emitted, valueType, place.type);
    qualifyConcreteOwnership(stored, place.type);
    const LocalVar* local = localVar(place.name);
    if (!local) fail("'__held' names no local");
    std::string address = local->address;
    std::string type = local->type;
    std::string before = emitOwnershipTake(expr.args[0]);
    if (type != "i8*") {
        std::string raw = nextTmp();
        emit("  " + raw + " = bitcast " + type + " " + before + " to i8*");
        before = raw;
    }
    usesAllocatorRuntime = true;
    emit("  call void @__azora_free(i8* " + before + ")");
    emit("  store " + type + " " + stored + ", " + type + "* " + address);
    return emitted;
}

/**
 * `__replace(place, value)`: the pack at [place], which its owners know by its
 * address, becomes [value]. The two exchange their fields, so what leaves is
 * destroyed as any pack is: with the old fields, in the new one's block.
 */
std::string LlvmCodegen::emitReplace(const IrExprCall& expr) {
    const IrExpr& place = expr.args[0];
    IrType type = typeOf(place);
    std::string mapped = mapType(type);
    std::string pack = mapped.substr(0, mapped.size() - 1);
    std::string value = coerceNumeric(emitExpr(expr.args[1]), typeOf(expr.args[1]), type);
    qualifyConcreteOwnership(value, type);
    std::string held = emitExpr(place);
    std::string incoming = nextTmp();
    emit("  " + incoming + " = load " + pack + ", " + mapped + " " + value);
    std::string outgoing = nextTmp();
    emit("  " + outgoing + " = load " + pack + ", " + mapped + " " + held);
    emit("  store " + pack + " " + incoming + ", " + mapped + " " + held);
    emit("  store " + pack + " " + outgoing + ", " + mapped + " " + value);
    std::string raw = nextTmp();
    emit("  " + raw + " = bitcast " + mapped + " " + value + " to i8*");
    usesAllocatorRuntime = true;
    emit("  call void @" + std::string(ownsNothing(type) ? "__azora_release" : "__azora_free") + "(i8* " + raw + ")");
    return "void";
}

/**
 * The address an `x!` argument is passed by: the variable's own slot, a field
 * or an array element in place. Storage of another width (an erased field), a
 * lazy or reactive binding, or a temporary is copied into a fresh slot that is
 * written back after the call.
 */
std::string LlvmCodegen::emitArgumentSlot(const IrExpr& arg, const IrType& paramType, std::vector<std::function<void()>>& writeBacks) {
    // A value the statement holds is lent where it is held: what the callee puts in its place is freed there.
    if (const IrExprCall* kept = as<IrExprCall>(arg); kept && kept->name == "__held") {
        emitHeld(*kept);
        return emitArgumentSlot(kept->args[0], paramType, writeBacks);
    }
    IrType argType = typeOf(arg);
    // The callee writes through the caller's own array, so it must agree on its layout.
    checkSharedElements(argType, paramType);
    std::string type = mapType(paramType);
    std::optional<std::pair<std::string, std::string>> direct;
    switch (arg.kind()) {
    case IrExprKind::Var: {
        const IrExprVar& v = cast<IrExprVar>(arg);
        if (reactiveStorage.contains(slotKey(currentFunctionName, v.name))) break;
        ensureLazyInitialized(v.name);
        if (const LocalVar* local = localVar(v.name)) {
            direct = std::make_pair(local->address, local->type);
        } else if (globalVars.count(v.name)) {
            direct = std::make_pair("@" + v.name, mapType(v.type));
        }
        break;
    }
    case IrExprKind::Member: {
        const IrExprMember& m = cast<IrExprMember>(arg);
        std::optional<FieldPtr> field = emitFieldPtr(m.target, m.name);
        if (field && field->inPlace) {
            // As an element that stands in its array: a copy is replaced, and its contents go back.
            usesStackSave = true;
            std::string mark = nextTmp();
            emit("  " + mark + " = call i8* @llvm.stacksave()");
            std::string spill = nextTmp();
            emit("  " + spill + " = alloca " + field->llvm);
            std::string raw = nextTmp();
            emit("  " + raw + " = bitcast " + field->llvm + " " + field->address + " to i8*");
            std::string box = emitBoxed(raw, str(inlineBytes(field->type)), field->llvm);
            emit("  store " + field->llvm + " " + box + ", " + field->llvm + "* " + spill);
            FieldPtr place = *field;
            writeBacks.push_back([this, place, spill, mark] {
                KeptElement left;
                left.value = nextTmp();
                left.owned = true;
                emit("  " + left.value + " = load " + place.llvm + ", " + place.llvm + "* " + spill);
                left.contents = nextTmp();
                emit("  " + left.contents + " = load " + removeSuffix(place.llvm, "*") + ", " + place.llvm + " " + left.value);
                emitFieldContents(place, left);
                emit("  call void @llvm.stackrestore(i8* " + mark + ")");
            });
            return spill;
        }
        if (field) direct = std::make_pair(field->address, field->llvm);
        break;
    }
    case IrExprKind::Index: {
        const IrExprIndex& ix = cast<IrExprIndex>(arg);
        if (!irIs<IrTypeArray>(typeOf(ix.target))) break;
        std::string raw = emitExpr(ix.target);
        std::string indexValue = emitExpr(ix.index);
        std::string index = indexToI64(indexValue, typeOf(ix.index));
        emitBoundsCheck(raw, index);
        std::string element = mapType(argType);
        const IrType& held = irCast<IrTypeArray>(typeOf(ix.target)).element;
        if (ElementLayout layout = elementLayout(raw, held); layout.asked() && element == type) {
            // An element that stands in its array has no slot to be replaced in: a copy is, and its contents go back.
            usesStackSave = true;
            std::string mark = nextTmp();
            emit("  " + mark + " = call i8* @llvm.stacksave()");
            std::string spill = nextTmp();
            emit("  " + spill + " = alloca " + type);
            std::string given = perLayout(layout, type + "*", [&] {
                emit("  store " + type + " " + emitBoxed(elementAddress(raw, index, layout.bytes), layout.bytes, type) + ", " + type + "* " + spill);
                return spill;
            }, [&] { return slotAddress(raw, index, type); });
            writeBacks.push_back([this, raw, index, held, type, spill, mark, layout] {
                perLayout(layout, "", [&]() -> std::string {
                    KeptElement left;
                    left.value = nextTmp();
                    left.owned = true;
                    emit("  " + left.value + " = load " + type + ", " + type + "* " + spill);
                    if (inlineBytes(held) > 0) {
                        left.contents = nextTmp();
                        emit("  " + left.contents + " = load " + type.substr(0, type.size() - 1) + ", " + type + " " + left.value);
                    }
                    emitContents(elementAddress(raw, index, layout.bytes), held, layout.bytes, left);
                    return "";
                }, [&]() -> std::string { return ""; });
                emit("  call void @llvm.stackrestore(i8* " + mark + ")");
            });
            return given;
        }
        std::string data = nextTmp();
        emit("  " + data + " = getelementptr i8, i8* " + raw + ", i64 8");
        std::string typed = nextTmp();
        emit("  " + typed + " = bitcast i8* " + data + " to " + element + "*");
        std::string address = nextTmp();
        emit("  " + address + " = getelementptr " + element + ", " + element + "* " + typed + ", i64 " + index);
        direct = std::make_pair(address, element);
        break;
    }
    default:
        break;
    }
    if (direct && direct->second == type) return direct->first;
    // Copy in, call, copy out. The slot is released after the call, so a call
    // in a loop does not grow the stack.
    std::string emitted = emitExpr(arg);
    std::string value = coerceNumeric(emitted, argType, paramType);
    usesStackSave = true;
    std::string mark = nextTmp();
    emit("  " + mark + " = call i8* @llvm.stacksave()");
    std::string spill = nextTmp();
    emit("  " + spill + " = alloca " + type);
    emit("  store " + type + " " + value + ", " + type + "* " + spill);
    IrType param = paramType;
    writeBacks.push_back([this, direct, type, spill, mark, param, argType] {
        if (direct) {
            std::string updated = nextTmp();
            emit("  " + updated + " = load " + type + ", " + type + "* " + spill);
            // A field declared as a type parameter is an erased slot, whatever type the value in it has here.
            std::string stored = direct->second == type ? updated : coerceNumeric(updated, param, mapType(argType) == direct->second ? argType : IrTypes::any());
            emit("  store " + direct->second + " " + stored + ", " + direct->second + "* " + direct->first);
        }
        emit("  call void @llvm.stackrestore(i8* " + mark + ")");
    });
    return spill;
}

/**
 * The address a closure's `T!` parameter of [type] is given for [arg]. The
 * closure may be generic code, which knows only that the place is an erased
 * slot: a pack or a spec's view is therefore handed over in a slot holding its
 * address, and a value narrower than an erased slot through one of that width.
 */
std::string LlvmCodegen::emitLentToClosure(const IrExpr& arg, const IrType& type, std::vector<std::function<void()>>& writeBacks) {
    std::string mapped = mapType(type);
    const IrTypeNamed* named = irAs<IrTypeNamed>(type);
    if ((named && structDefs.contains(named->name)) || isSpecValue(type)) {
        std::string value = emitArgumentOf(arg, type, true);
        std::string slot = emitEntrySlot(mapped);
        emit("  store " + mapped + " " + value + ", " + mapped + "* " + slot);
        return slot;
    }
    std::string place = emitArgumentSlot(arg, type, writeBacks);
    if (sizeOfScalar(type) >= ERASED_SLOT_BYTES) return place;
    std::string wide = emitEntrySlot("i64");
    emit("  store i64 0, i64* " + wide);
    std::string slot = nextTmp();
    emit("  " + slot + " = bitcast i64* " + wide + " to " + mapped + "*");
    std::string given = nextTmp();
    emit("  " + given + " = load " + mapped + ", " + mapped + "* " + place);
    emit("  store " + mapped + " " + given + ", " + mapped + "* " + slot);
    // Before what [place] itself has to put back, which was pushed first.
    writeBacks.push_back([this, mapped, slot, place] {
        std::string left = nextTmp();
        emit("  " + left + " = load " + mapped + ", " + mapped + "* " + slot);
        emit("  store " + mapped + " " + left + ", " + mapped + "* " + place);
    });
    return slot;
}

/** The C type of [type]: a function is a plain function pointer. */
std::string LlvmCodegen::nativeType(const IrType& type) {
    if (const IrTypeFunction* function = irAs<IrTypeFunction>(type)) {
        std::string params;
        for (size_t i = 0; i < function->params.size(); i++) {
            if (i > 0) params += ", ";
            params += nativeType(function->params[i]);
        }
        return abiReturnType(function->ret) + " (" + params + ")*";
    }
    return mapType(type);
}

/** A C parameter's type with its ABI extension attribute, if any. */
std::string LlvmCodegen::nativeParameterType(const IrType& type) {
    std::string extension = NativeAbi::extension(type);
    return nativeType(type) + (extension.empty() ? "" : " " + trimEnd(extension));
}

/** A C result's type with its ABI extension attribute, if any. */
std::string LlvmCodegen::nativeReturnType(const IrType& type) { return NativeAbi::extension(type) + abiReturnType(type); }

/** A stateless lambda passed to C: it has static lifetime and needs no environment pointer. */
std::string LlvmCodegen::emitNativeCallback(const IrExpr& argument, const IrTypeFunction& type) {
    NativeAbi::checkCallback(type);
    const IrExprLambda* lambda = as<IrExprLambda>(argument);
    if (!lambda) {
        fail("LLVM C callbacks require a direct lambda without captures; stored Azora closures need an explicit context adapter");
    }
    if (!collectCaptures(*lambda).empty()) {
        fail("LLVM C callbacks cannot capture values; use an explicit context pointer and a lifetime-managed adapter");
    }
    int32_t id = taskContextCounter++;
    std::string bodyName = "__azora_c_callback_body_" + str(id);
    std::string name = "__azora_c_callback_" + str(id);
    std::string rendered = renderDeferredFunction([&] { emitClosureBody(bodyName, "%azora.unused.ctx", {}, *lambda); });
    deferredFunctions.push_back(rendered);
    std::vector<std::string> params;
    for (size_t index = 0; index < type.params.size(); index++) params.push_back(nativeParameterType(type.params[index]) + " %a" + str((int)index));
    std::vector<std::string> args;
    // C hands every argument over by value: a `T!` parameter's place is the wrapper's own.
    std::string slots;
    const IrTypeFunction& own = irCast<IrTypeFunction>(lambda->type);
    for (size_t index = 0; index < type.params.size(); index++) {
        std::string mapped = mapType(type.params[index]);
        std::string value = mapped + " %a" + str((int)index);
        if (lendsPlace(own, (int32_t)index)) {
            std::string slot = "%p" + str((int)index);
            slots += "  " + slot + " = alloca " + mapped + "\n  store " + value + ", " + mapped + "* " + slot + "\n";
            value = mapped + "* " + slot;
        }
        args.push_back(value);
    }
    std::string body;
    body += "define " + nativeReturnType(type.ret) + " @" + name + "(" + join(params, ", ") + ") {\n";
    body += "entry:\n" + slots;
    std::string arguments = "i8* null";
    for (const std::string& a : args) arguments += ", " + a;
    if (irIs<IrTypeUnit>(type.ret)) {
        body += "  call void @" + bodyName + "(" + arguments + ")\n";
        body += "  ret void\n";
    } else {
        body += "  %result = call " + mapType(type.ret) + " @" + bodyName + "(" + arguments + ")\n";
        body += "  ret " + mapType(type.ret) + " %result\n";
    }
    body += "}\n";
    deferredFunctions.push_back(body);
    return "@" + name;
}

/**
 * A tuple is a heap aggregate of erased slots: each component takes eight
 * bytes and holds the bits an erased `Any` holds for it, so concrete and
 * erased code share one layout - the `(Cent, Cent)` built here is the `(T, T)`
 * a generic function reads. A 16-byte value or a vector is in a cell of its
 * own there, as in any erased slot, and its optional is an `Any?`. Another
 * optional is stored as itself, in a slot of its width, as `Any?` is.
 */
std::pair<std::vector<int32_t>, int32_t> LlvmCodegen::tupleOffsets(const std::vector<IrType>& types) {
    int32_t end = 0;
    std::vector<int32_t> offsets;
    for (const IrType& type : types) {
        offsets.push_back(end);
        end += tupleSlotWidth(type);
    }
    return {offsets, end};
}

int32_t LlvmCodegen::tupleSlotWidth(const IrType& type) {
    IrType storage = tupleStorage(*this, type);
    if (fitsErasedSlot(storage)) return ERASED_SLOT_BYTES;
    return (sizeOfScalar(storage) + ERASED_SLOT_BYTES - 1) / ERASED_SLOT_BYTES * ERASED_SLOT_BYTES;
}

/** An erased generic slot: `Any`, or an erased `Any?`. */
bool LlvmCodegen::isErasedSlot(const IrType& type) {
    if (irIs<IrTypeAny>(type)) return true;
    const IrTypeNullable* nullable = irAs<IrTypeNullable>(type);
    return nullable && irIs<IrTypeAny>(nullable->inner);
}

/** True when a value of [type] travels through an erased `Any` slot as its bits. */
bool LlvmCodegen::fitsErasedSlot(const IrType& type) { return sizeOfScalar(type) <= ERASED_SLOT_BYTES; }

/** [value] of [type] as the bits an erased `Any` slot holds for it. */
std::string LlvmCodegen::erasedBits(const std::string& value, const IrType& type) {
    std::string llvm = mapType(type);
    if (llvm == "i8*") return value;
    // Every integer-shaped value - Unit's byte included - is its bits, zero-extended.
    if (isLlvmInteger(llvm)) {
        std::string t = nextTmp();
        emit("  " + t + " = inttoptr " + llvm + " " + value + " to i8*");
        return t;
    }
    return coerceNumeric(value, type, IrTypes::any());
}

/** The erased slot [bits] read back as a value of [type]; the inverse of erasedBits. */
std::string LlvmCodegen::fromErasedBits(const std::string& bits, const IrType& type) {
    std::string llvm = mapType(type);
    if (llvm == "i8*") return bits;
    if (isLlvmInteger(llvm)) {
        std::string t = nextTmp();
        emit("  " + t + " = ptrtoint i8* " + bits + " to " + llvm);
        return t;
    }
    return coerceNumeric(bits, IrTypes::any(), type);
}

std::string LlvmCodegen::emitTupleLit(const IrExprTupleLit& expr) {
    std::vector<IrType> types;
    if (const IrTypeTuple* tuple = irAs<IrTypeTuple>(expr.type)) {
        types = tuple->elements;
    } else {
        for (const IrExpr& e : expr.elements) types.push_back(typeOf(e));
    }
    auto [offsets, size] = tupleOffsets(types);
    // Components are evaluated left to right before the storage exists.
    std::vector<std::string> values;
    for (size_t i = 0; i < expr.elements.size(); i++) {
        const IrExpr& element = expr.elements[i];
        const IrType& componentType = at(types, (int64_t)i);
        IrType storage = tupleStorage(*this, componentType);
        std::string emitted = emitExpr(element);
        std::string value = coerceNumeric(coerceNumeric(emitted, typeOf(element), componentType), componentType, storage);
        values.push_back(fitsErasedSlot(storage) ? erasedBits(value, storage) : value);
    }
    std::string raw = emitHeapAlloc(str(std::max(size, 1)));
    for (size_t i = 0; i < values.size(); i++) {
        IrType storage = tupleStorage(*this, types[i]);
        std::string stored = fitsErasedSlot(storage) ? "i8*" : mapType(storage);
        std::string slot = nextTmp();
        emit("  " + slot + " = getelementptr i8, i8* " + raw + ", i64 " + str(offsets[i]));
        std::string typed = nextTmp();
        emit("  " + typed + " = bitcast i8* " + slot + " to " + stored + "*");
        emit("  store " + stored + " " + values[i] + ", " + stored + "* " + typed + ", align 1");
    }
    registerTupleDrop(raw, expr, types);
    return raw;
}

/** Has the tuple built at [raw] free, when it goes, the parts [expr] gives it, and the cells made for its 16-byte parts. */
void LlvmCodegen::registerTupleDrop(const std::string& raw, const IrExprTupleLit& expr, const std::vector<IrType>& types) {
    if (!ownsTuples) return;
    std::vector<int32_t> offsets = tupleOffsets(types).first;
    std::vector<int32_t> owned;
    std::string key = "tuple:";
    for (size_t i = 0; i < types.size() && i < expr.elements.size(); i++) {
        // A cell is made here for a part whose slot holds one; an optional's is before its flag.
        IrType storage = tupleStorage(*this, types[i]);
        IrType given = typeOf(expr.elements[i]);
        const IrTypeNullable* optional = irAs<IrTypeNullable>(storage);
        auto inCell = [&](const IrType& type) {
            const IrTypeNullable* wide = optional ? irAs<IrTypeNullable>(type) : nullptr;
            return heldInCell(wide ? nullableInner(*wide) : type, IrTypes::any());
        };
        bool cell = isErasedSlot(storage) && (inCell(types[i]) || inCell(given));
        if (!cell && !expr.owns(i)) continue;
        owned.push_back(offsets[i]);
        key += str(offsets[i]) + ",";
    }
    if (owned.empty()) return;
    std::string name;
    if (const std::string* existing = ownershipDrops.get(key)) {
        name = *existing;
    } else {
        std::string symbol = "__azora_drop_tuple_" + str((int)ownershipDrops.size());
        std::string body = "define void @" + symbol + "(i8* %raw, i64 %count) {\nentry:\n";
        for (size_t k = owned.size(); k-- > 0;) {
            std::string n = str((int)k);
            body += "  %slot.raw." + n + " = getelementptr i8, i8* %raw, i64 " + str(owned[k]) + "\n";
            body += "  %slot." + n + " = bitcast i8* %slot.raw." + n + " to i8**\n";
            body += "  %value." + n + " = load i8*, i8** %slot." + n + ", align 1\n";
            body += "  store i8* null, i8** %slot." + n + ", align 1\n";
            body += "  call void @__azora_free(i8* %value." + n + ")\n";
        }
        body += "  ret void\n}\n";
        deferredFunctions.push_back(body);
        ownershipDrops.set(key, symbol);
        name = symbol;
    }
    usesAllocatorRuntime = true;
    emit("  call void @__azora_set_drop(i8* " + raw + ", void (i8*, i64)* @" + name + ", i64 1)");
}

/** Where [expr] is kept in its tuple, for a part held there as a pointer; none for one held as its bits, or in a cell. */
std::optional<std::string> LlvmCodegen::tupleSlot(const IrExprTupleAccess& expr) {
    IrType targetType = typeOf(expr.target);
    const IrTypeTuple* tuple = irAs<IrTypeTuple>(targetType);
    if (!tuple) return std::nullopt;
    const IrType& component = at(tuple->elements, expr.index);
    if (mapType(component).back() != '*' || mapType(expr.type).back() != '*') return std::nullopt;
    std::string raw = emitExpr(expr.target);
    std::string slot = nextTmp();
    emit("  " + slot + " = getelementptr i8, i8* " + raw + ", i64 " + str(tupleOffsets(tuple->elements).first[(size_t)expr.index]));
    std::string typed = nextTmp();
    emit("  " + typed + " = bitcast i8* " + slot + " to i8**");
    return typed;
}

std::string LlvmCodegen::emitTupleAccess(const IrExprTupleAccess& expr) {
    IrType targetType = typeOf(expr.target);
    const IrTypeTuple* tuple = irAs<IrTypeTuple>(targetType);
    if (!tuple) fail("tuple component ." + str(expr.index) + " of " + toString(targetType) + " has no tuple layout");
    const std::vector<IrType>& types = tuple->elements;
    const IrType& component = at(types, expr.index);
    IrType storage = tupleStorage(*this, component);
    bool erased = fitsErasedSlot(storage);
    std::string stored = erased ? "i8*" : mapType(storage);
    std::string raw = emitExpr(expr.target);
    std::string slot = nextTmp();
    emit("  " + slot + " = getelementptr i8, i8* " + raw + ", i64 " + str(tupleOffsets(types).first[(size_t)expr.index]));
    std::string typed = nextTmp();
    emit("  " + typed + " = bitcast i8* " + slot + " to " + stored + "*");
    std::string loaded = nextTmp();
    emit("  " + loaded + " = load " + stored + ", " + stored + "* " + typed + ", align 1");
    std::string value = coerceNumeric(erased ? fromErasedBits(loaded, storage) : loaded, storage, component);
    return coerceNumeric(value, component, expr.type);
}

std::string LlvmCodegen::emitPointerAlloc(const IrExpr& valueExpr, const IrType& pointerType) {
    std::string value = emitExpr(valueExpr);
    IrType valueType = typeOf(valueExpr);
    if (const IrTypeArray* arrayType = irAs<IrTypeArray>(valueType)) {
        // The elements move into a buffer of their own: the pointer must be one
        // `purge` can release, not an address inside the array.
        int32_t width = sizeOfScalar(arrayType->element);
        const IrTypePointer* pointer = irAs<IrTypePointer>(pointerType);
        if (pointer && sizeOfScalar(pointer->inner) != width) {
            fail("alloc of " + toString(valueType) + " as " + toString(pointer->inner) + " changes the element slot width");
        }
        std::string lengthSlot = nextTmp();
        emit("  " + lengthSlot + " = bitcast i8* " + value + " to i64*");
        std::string length = nextTmp();
        emit("  " + length + " = load i64, i64* " + lengthSlot);
        std::string bytes = nextTmp();
        emit("  " + bytes + " = mul i64 " + length + ", " + str(width));
        std::string buffer = emitHeapAlloc(bytes);
        usesMemcpy = true;
        auto slots = [&]() -> std::string {
            std::string data = nextTmp();
            emit("  " + data + " = getelementptr i8, i8* " + value + ", i64 8");
            std::string copied = nextTmp();
            emit("  " + copied + " = call i8* @memcpy(i8* " + buffer + ", i8* " + data + ", i64 " + bytes + ")");
            return "";
        };
        if (ElementLayout layout = elementLayout(value, arrayType->element); layout.asked()) {
            // The buffer's slots hold addresses: each element that stands in the array gets a block.
            perLayout(layout, "", [&]() -> std::string {
                usesElements = true;
                emit("  call void @__azora_elements_apart(i8* " + value + ", i64 " + layout.bytes + ", i8* " + buffer + ")");
                return "";
            }, slots);
        } else {
            slots();
        }
        registerPointerDrop(buffer, arrayType->element, length);
        // The array itself is still its owner's, with nothing to destroy but its block.
        if (irIs<IrTypeAny>(arrayType->element) || copiesOnIsolation(arrayType->element) || irIs<IrTypeNamed>(arrayType->element) ||
            irIs<IrTypeNullable>(arrayType->element)) {
            emit("  call void @__azora_set_array_drop(i8* " + value + ", void (i8*, i64)* null)");
        }
        return buffer;
    }
    std::string raw = emitHeapAlloc(str(sizeOfScalar(valueType)));
    std::string typed = nextTmp();
    std::string ptrType = mapType(valueType) + "*";
    emit("  " + typed + " = bitcast i8* " + raw + " to " + ptrType);
    emit("  store " + mapType(valueType) + " " + value + ", " + ptrType + " " + typed + ", align 1");
    registerPointerDrop(raw, valueType, "1");
    return raw;
}

std::string LlvmCodegen::emitPointerBufferAlloc(const IrExprCall& expr) {
    const IrExpr& countExpr = single(expr.args);
    std::string count = emitExpr(countExpr);
    std::string countType = mapType(typeOf(countExpr));
    std::string count64 = count;
    if (countType != "i64") {
        count64 = nextTmp();
        emit("  " + count64 + " = sext " + countType + " " + count + " to i64");
    }
    const IrTypePointer* pointer = irAs<IrTypePointer>(expr.type);
    IrType elementType = pointer ? pointer->slot() : IrTypes::any();
    // Zeroed, as `.()` is each element's default.
    usesAllocatorRuntime = true;
    usesZeroedAlloc = true;
    std::string raw = nextTmp();
    emit("  " + raw + " = call i8* @__azora_alloc_zeroed(i64 " + count64 + ", i64 " + str(sizeOfScalar(elementType)) + ")");
    registerPointerDrop(raw, elementType, count64);
    return raw;
}

std::string LlvmCodegen::emitPointerDeref(const IrExpr& ptrExpr, const IrType& resultType) {
    std::string ptr = emitExpr(ptrExpr);
    const IrTypePointer* pointer = irAs<IrTypePointer>(typeOf(ptrExpr));
    const IrType& slot = pointer && pointer->stored ? pointer->stored : resultType;
    std::string typed = nextTmp();
    std::string ptrType = mapType(slot) + "*";
    emit("  " + typed + " = bitcast i8* " + ptr + " to " + ptrType);
    std::string value = nextTmp();
    emit("  " + value + " = load " + mapType(slot) + ", " + ptrType + " " + typed + ", align 1");
    return coerceNumeric(value, slot, resultType);
}

void LlvmCodegen::emitPointerAssign(const IrExpr& ptrExpr, const IrExpr& valueExpr) {
    std::string ptr = emitExpr(ptrExpr);
    const IrTypePointer* pointer = irAs<IrTypePointer>(typeOf(ptrExpr));
    IrType pointee = pointer ? pointer->inner : typeOf(valueExpr);
    std::string raw = emitExpr(valueExpr);
    std::string value = coerceNumeric(raw, typeOf(valueExpr), pointee);
    bool text = TextCleanup::isText(pointee);
    if (pointer && pointer->stored) {
        value = coerceNumeric(value, pointee, pointer->stored);
        pointee = pointer->stored;
    }
    std::string typed = nextTmp();
    std::string ptrType = mapType(pointee) + "*";
    emit("  " + typed + " = bitcast i8* " + ptr + " to " + ptrType);
    std::string before;
    if (text) {
        before = nextTmp();
        emit("  " + before + " = load i8*, " + ptrType + " " + typed + ", align 1");
    }
    emit("  store " + mapType(pointee) + " " + value + ", " + ptrType + " " + typed + ", align 1");
    freeBuilt(before);
}

std::string LlvmCodegen::emitPrintln(const IrExprCall& expr, bool newline /*= true*/) {
    std::string nl = newline ? "\n" : "";
    if (expr.args.empty()) {
        printfFmt("", {});
        if (newline) printNewline();
        return "void";
    }

    const IrExpr& arg = expr.args[0];
    IrType argType = typeOf(arg);
    if (irIs<IrTypeString>(argType)) {
        // A template or concatenation printed here is built for the print alone.
        TextPiece v = textOf(arg);
        if (newline) {
            usesPuts = true;
            std::string unused = nextTmp();
            emit("  " + unused + " = call i32 @puts(i8* " + v.text + ")");
        } else {
            printfFmt("%s", {"i8* " + v.text});
        }
        freeBuilt(v);
    } else if (irIs<IrTypeChar>(argType)) {
        printChar(emitExpr(arg), nl);
    } else if (isIntegerOf(argType, 32, true) || isIntegerOf(argType, 8, true) || isIntegerOf(argType, 16, true)) {
        std::string emitted = emitExpr(arg);
        std::string v = coerceToI32(emitted, argType);
        printfFmt("%d" + nl, {"i32 " + v});
    } else if (isIntegerOf(argType, 32, false) || isIntegerOf(argType, 8, false) || isIntegerOf(argType, 16, false)) {
        std::string emitted = emitExpr(arg);
        std::string v = coerceToI32(emitted, argType);
        printfFmt("%u" + nl, {"i32 " + v});
    } else if (isIntegerOf(argType, 64, true)) {
        std::string v = emitExpr(arg);
        printfFmt("%lld" + nl, {"i64 " + v});
    } else if (isIntegerOf(argType, 64, false)) {
        std::string v = emitExpr(arg);
        printfFmt("%llu" + nl, {"i64 " + v});
    } else if (isIntegerOf(argType, 128, true) || isIntegerOf(argType, 128, false)) {
        // printf has no 128-bit conversion: the runtime writes the digits.
        std::string emitted = emitExpr(arg);
        std::string text = wideToString(emitted, argType);
        printfFmt("%s" + nl, {"i8* " + text});
        freeBuilt(text);
    } else if (irIs<IrTypeDouble>(argType) || irIs<IrTypeFloat>(argType) || irIs<IrTypeQuad>(argType)) {
        std::string v = emitExpr(arg);
        printReal(v, argType, nl);
    } else if (irIs<IrTypeBool>(argType)) {
        std::string v = emitExpr(arg);
        std::string s = boolToStr(v);
        if (newline) {
            usesPuts = true;
            std::string unused = nextTmp();
            emit("  " + unused + " = call i32 @puts(i8* " + s + ")");
        } else {
            printfFmt("%s", {"i8* " + s});
        }
    } else if (const IrTypeNullable* nullable = irAs<IrTypeNullable>(argType)) {
        // A nullable prints what it holds, or `null`.
        IrType inner = nullableInner(*nullable);
        std::string value = emitExpr(arg);
        std::string isNull = nextTmp();
        if (isFlagged(argType)) {
            std::string present = presentFlag(value, *nullable);
            emit("  " + isNull + " = xor i1 " + present + ", true");
        } else {
            emit("  " + isNull + " = icmp eq i8* " + value + ", null");
        }
        std::string absent = "print.null." + str(labelCounter++);
        std::string present = "print.value." + str(labelCounter++);
        std::string printed = "print.done." + str(labelCounter++);
        emit("  br i1 " + isNull + ", label %" + absent + ", label %" + present);
        emit(absent + ":");
        std::string nullText = addTextConstant("null");
        if (newline) {
            usesPuts = true;
            std::string unused = nextTmp();
            emit("  " + unused + " = call i32 @puts(i8* " + nullText + ")");
        } else {
            printfFmt("%s", {"i8* " + nullText});
        }
        emit("  br label %" + printed);
        emit(present + ":");
        std::string held = isFlagged(argType) ? heldValue(value, *nullable) : value;
        emitPrintHeld(held, inner, nl, newline);
        emit("  br label %" + printed);
        emit(printed + ":");
    } else {
        printText(textOf(arg), newline);
    }
    return "void";
}

/** Prints [piece], on a line of its own when [newline], and frees what was built for it. */
void LlvmCodegen::printText(const TextPiece& piece, bool newline) {
    if (newline) {
        usesPuts = true;
        std::string unused = nextTmp();
        emit("  " + unused + " = call i32 @puts(i8* " + piece.text + ")");
    } else {
        printfFmt("%s", {"i8* " + piece.text});
    }
    freeBuilt(piece);
}

/** Prints the code point [value] as its UTF-8 text, then [nl]. */
void LlvmCodegen::printChar(const std::string& value, const std::string& nl) {
    usesUtf8 = true;
    std::string text = nextTmp();
    emit("  " + text + " = call i8* @__azora_char_to_str(i32 " + value + ")");
    printfFmt("%s" + nl, {"i8* " + text});
    usesAllocatorRuntime = true;
    emit("  call void @__azora_free(i8* " + text + ")");
}

/**
 * The text of the real number [value] of [type], as every target writes it: the
 * core library's `_floatText` or `_doubleText` (a Quad is written as the Double
 * nearest it). The caller owns the text.
 */
std::string LlvmCodegen::realText(const std::string& value, const IrType& type) {
    std::string tmp = nextTmp();
    if (irIs<IrTypeFloat>(type)) {
        emit("  " + tmp + " = call i8* @" + std::string(Intrinsics::FLOAT_TEXT) + "(float " + value + ")");
        return tmp;
    }
    std::string d = value;
    if (irIs<IrTypeQuad>(type)) {
        d = convertFromQuad(value, IrTypes::doubleType());
    } else if (irIs<IrTypeHalf>(type)) {
        d = nextTmp();
        emit("  " + d + " = fpext half " + value + " to double");
    }
    emit("  " + tmp + " = call i8* @" + std::string(Intrinsics::DOUBLE_TEXT) + "(double " + d + ")");
    return tmp;
}

/** Prints the real number [value] of [type] as its text, then [nl]. */
void LlvmCodegen::printReal(const std::string& value, const IrType& type, const std::string& nl) {
    std::string text = realText(value, type);
    printfFmt("%s" + nl, {"i8* " + text});
    usesAllocatorRuntime = true;
    emit("  call void @__azora_free(i8* " + text + ")");
}

/**
 * What a non-null nullable holds, printed as its own type would be: [pointer]
 * is the held value itself for a flagged nullable, and the reference for one
 * whose null is the address 0.
 */
void LlvmCodegen::emitPrintHeld(const std::string& pointer, const IrType& inner, const std::string& nl, bool newline) {
    if (irIs<IrTypeString>(inner) || irIs<IrTypeNamed>(inner)) {
        if (newline) {
            usesPuts = true;
            std::string unused = nextTmp();
            emit("  " + unused + " = call i32 @puts(i8* " + pointer + ")");
        } else {
            printfFmt("%s", {"i8* " + pointer});
        }
    } else if (irIs<IrTypeBool>(inner)) {
        std::string text = boolToStr(pointer);
        if (newline) {
            usesPuts = true;
            std::string unused = nextTmp();
            emit("  " + unused + " = call i32 @puts(i8* " + text + ")");
        } else {
            printfFmt("%s", {"i8* " + text});
        }
    } else if (IrTypes::isFloat(inner)) {
        printReal(pointer, inner, nl);
    } else if (irIs<IrTypeChar>(inner)) {
        printChar(pointer, nl);
    } else if (IrTypes::isInteger(inner) && !isIntegerOf(inner, 128, true) && !isIntegerOf(inner, 128, false)) {
        std::string value = widenToI64(pointer, inner);
        std::string format = isUnsigned(inner) ? "%llu" + nl : "%lld" + nl;
        printfFmt(format, {"i64 " + value});
    } else {
        printText(textOfValue(pointer, inner), newline);
    }
}

/** Emits a `printf` call with the given format and already-typed arguments. */
void LlvmCodegen::printfFmt(const std::string& fmt, const std::vector<std::string>& args) {
    usesPrintf = true;
    std::string all = "i8* " + addTextConstant(fmt);
    for (const std::string& a : args) all += ", " + a;
    std::string unused = nextTmp();
    emit("  " + unused + " = call i32 (i8*, ...) @printf(" + all + ")");
}

void LlvmCodegen::printNewline() {
    usesPrintf = true;
    printfFmt("\n", {});
}

// -----------------------------------------------------------------------
// Value conversion helpers (printf varargs and string building)
// -----------------------------------------------------------------------

/** Sign/zero-extends a sub-i32 integer value to i32 for printf varargs. */
std::string LlvmCodegen::coerceToI32(const std::string& value, const IrType& type) {
    if (isIntegerOf(type, 32, true) || isIntegerOf(type, 32, false)) return value;
    if (isIntegerOf(type, 8, true) || isIntegerOf(type, 16, true)) {
        std::string t = nextTmp();
        emit("  " + t + " = sext " + mapType(type) + " " + value + " to i32");
        return t;
    }
    if (irIs<IrTypeChar>(type) || isIntegerOf(type, 8, false) || isIntegerOf(type, 16, false)) {
        std::string t = nextTmp();
        emit("  " + t + " = zext " + mapType(type) + " " + value + " to i32");
        return t;
    }
    if (isIntegerOf(type, 64, true) || isIntegerOf(type, 64, false) || irIs<IrTypeISize>(type) || irIs<IrTypeUSize>(type)) {
        std::string t = nextTmp();
        emit("  " + t + " = trunc i64 " + value + " to i32");
        return t;
    }
    if (isIntegerOf(type, 128, true) || isIntegerOf(type, 128, false)) {
        std::string t = nextTmp();
        emit("  " + t + " = trunc i128 " + value + " to i32");
        return t;
    }
    return value;
}

/** An `i8*` C string for any scalar value (used by interpolation); the caller keeps it (textOf). */
std::string LlvmCodegen::stringify(const IrExpr& expr) { return textOf(expr).text; }

/** [raw], a value of [type], rendered as a string the caller keeps (textOfValue). */
std::string LlvmCodegen::stringifyValue(const std::string& raw, const IrType& type) { return textOfValue(raw, type).text; }

/**
 * [expr] as interpolation writes it: a nullable renders as what it holds, or
 * `null`. A template or a concatenation builds its string for this use alone,
 * and so does a value converted to text: the piece names that allocation.
 */
LlvmCodegen::TextPiece LlvmCodegen::textOf(const IrExpr& expr) {
    if (const IrExprStringTemplate* t = as<IrExprStringTemplate>(expr)) return templateText(*t);
    if (const IrExprBinary* b = as<IrExprBinary>(expr); b && concatenates(*b)) return concatText(*b);
    // An erased value does not say what it is; textOfValue refuses it.
    if (irIs<IrTypeAny>(typeOf(expr))) return textOfValue(emitExpr(expr), IrTypes::any());
    if (TextCleanup::buildsText(expr)) {
        std::string text = emitExpr(expr);
        return TextPiece{text, text};
    }
    // One the program built for this use, on some path at least.
    bool loose = TextCleanup::looseText(expr);
    IrType exprType = typeOf(expr);
    const IrTypeNullable* nullable = irAs<IrTypeNullable>(exprType);
    if (!nullable) {
        std::string value = emitExpr(expr);
        return loose ? TextPiece{value, value} : textOfValue(value, exprType);
    }
    IrType inner = nullableInner(*nullable);
    std::string value = emitExpr(expr);
    std::string isNull = nextTmp();
    if (isFlagged(exprType)) {
        std::string present = presentFlag(value, *nullable);
        emit("  " + isNull + " = xor i1 " + present + ", true");
    } else {
        emit("  " + isNull + " = icmp eq i8* " + value + ", null");
    }
    std::string present = nextLabel("template.value");
    std::string absent = nextLabel("template.null");
    std::string done = nextLabel("template.done");
    emitTerminator("  br i1 " + isNull + ", label %" + absent + ", label %" + present);
    startBlock(present);
    std::string held = isFlagged(exprType) ? heldValue(value, *nullable) : coerceNumeric(value, IrTypes::any(), inner);
    TextPiece text = textOfValue(held, inner);
    std::string textBlock = currentBlock;
    emitTerminator("  br label %" + done);
    startBlock(absent);
    std::string nullText = addTextConstant("null");
    std::string nullBlock = currentBlock;
    emitTerminator("  br label %" + done);
    startBlock(done);
    std::string result = nextTmp();
    emit("  " + result + " = phi i8* [ " + text.text + ", %" + textBlock + " ], [ " + nullText + ", %" + nullBlock + " ]");
    if (loose) return TextPiece{result, value};
    if (text.built.empty()) return TextPiece{result, ""};
    // `null` is a constant: nothing was built on that path.
    std::string built = nextTmp();
    emit("  " + built + " = phi i8* [ " + text.built + ", %" + textBlock + " ], [ null, %" + nullBlock + " ]");
    return TextPiece{result, built};
}

/** [raw], a value of [type], rendered as a string; a conversion builds the text for this use alone. */
LlvmCodegen::TextPiece LlvmCodegen::textOfValue(const std::string& raw, const IrType& type) {
    if (irIs<IrTypeString>(type)) return TextPiece{raw, ""};
    if (irIs<IrTypeBool>(type)) return TextPiece{boolToStr(raw), ""};
    if (irIs<IrTypeChar>(type)) {
        usesUtf8 = true;
        std::string tmp = nextTmp();
        emit("  " + tmp + " = call i8* @__azora_char_to_str(i32 " + raw + ")");
        return TextPiece{tmp, tmp};
    }
    if (IrTypes::isFloat(type)) {
        std::string text = realText(raw, type);
        return TextPiece{text, text};
    }
    if (irIs<IrTypeUnit>(type)) return TextPiece{addTextConstant("Unit"), ""};
    // A pack that says nothing about how it prints renders as its type name.
    if (const IrTypeNamed* named = irAs<IrTypeNamed>(type); named && structDefs.contains(named->name)) return TextPiece{addTextConstant(named->name), ""};
    if (isIntegerOf(type, 128, true) || isIntegerOf(type, 128, false)) {
        std::string text = wideToString(raw, type);
        return TextPiece{text, text};
    }
    // Integer types: widened to 64 bits, then formatted (unsigned with %llu).
    if (!IrTypes::isInteger(type)) fail("the LLVM target cannot write a value of type " + toString(type) + " as text");
    usesSnprintf = true;
    usesMalloc = true;
    std::string v = widenToI64(raw, type);
    std::string tmp = nextTmp();
    if (isUnsigned(type)) {
        usesUintToStr = true;
        emit("  " + tmp + " = call i8* @__azora_uint_to_str(i64 " + v + ")");
    } else {
        usesIntToStr = true;
        emit("  " + tmp + " = call i8* @__azora_int_to_str(i64 " + v + ")");
    }
    return TextPiece{tmp, tmp};
}

/** Frees [built], text a TextPiece built for one use, once that use is done ("" frees nothing). */
void LlvmCodegen::freeBuilt(const std::string& built) {
    if (built.empty()) return;
    usesAllocatorRuntime = true;
    emit("  call void @__azora_free(i8* " + built + ")");
}

void LlvmCodegen::freeBuilt(const TextPiece& piece) { freeBuilt(piece.built); }

/** A `Cent`'s or `UCent`'s decimal text, written by the runtime. */
std::string LlvmCodegen::wideToString(const std::string& value, const IrType& type) {
    usesWideToStr = true;
    usesAllocatorRuntime = true;
    std::string text = nextTmp();
    emit("  " + text + " = call i8* @__azora_wide_to_str(i128 " + value + ", i1 " + (isIntegerOf(type, 128, true) ? "true" : "false") + ")");
    return text;
}

std::string LlvmCodegen::widenToI64(const std::string& value, const IrType& type) {
    std::string llvmType = mapType(type);
    // Erased and reference values use a pointer ABI: their bits are kept with ptrtoint.
    if (endsWith(llvmType, "*")) {
        std::string tmp = nextTmp();
        emit("  " + tmp + " = ptrtoint " + llvmType + " " + value + " to i64");
        return tmp;
    }
    if (isIntegerOf(type, 64, true) || isIntegerOf(type, 64, false) || irIs<IrTypeISize>(type) || irIs<IrTypeUSize>(type)) return value;
    if (isIntegerOf(type, 128, true) || isIntegerOf(type, 128, false)) {
        std::string tmp = nextTmp();
        emit("  " + tmp + " = trunc i128 " + value + " to i64");
        return tmp;
    }
    if (isIntegerOf(type, 32, false) || isIntegerOf(type, 8, false) || isIntegerOf(type, 16, false) || irIs<IrTypeChar>(type)) {
        std::string tmp = nextTmp();
        emit("  " + tmp + " = zext " + llvmType + " " + value + " to i64");
        return tmp;
    }
    std::string tmp = nextTmp();
    emit("  " + tmp + " = sext " + llvmType + " " + value + " to i64");
    return tmp;
}

/** Selects the `"true"`/`"false"` C string for a boolean value. */
std::string LlvmCodegen::boolToStr(const std::string& value) {
    std::string sel = nextTmp();
    emit("  " + sel + " = select i1 " + value + ", i8* " + addTextConstant("true") + ", i8* " + addTextConstant("false"));
    return sel;
}

}  // namespace azora
