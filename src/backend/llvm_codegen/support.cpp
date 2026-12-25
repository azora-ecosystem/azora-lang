// LlvmCodegen: type mapping, nullable representation, argument layout checks,
// constants, names, string constants and the emission primitives.
#include "backend/llvm_codegen.h"

#include "backend/binary128.h"
#include "base/chars.h"
#include "base/failure.h"
#include "base/numbers.h"
#include "base/text.h"

#include <bit>
#include <cstring>

namespace azora {

namespace {

/** The closure representation: a function pointer plus its captured environment. */
const char* const CLOSURE_TYPE_DEFINITION = "%azora.closure = type { i8*, i8* }";

/** [bits] as 16 upper-case hex digits. */
std::string hex16(uint64_t bits) {
    static const char* const digits = "0123456789ABCDEF";
    std::string out(16, '0');
    for (int i = 15; i >= 0; i--) {
        out[(size_t)i] = digits[bits & 0xF];
        bits >>= 4;
    }
    return out;
}

}  // namespace

/** A function's ABI result type: Unit is erased and Nothing has no return edge. */
std::string LlvmCodegen::abiReturnType(const IrType& type) {
    if (irIs<IrTypeUnit>(type) || irIs<IrTypeNothing>(type)) return "void";
    return mapType(type);
}

// -----------------------------------------------------------------------
// Nullable values
//
// A `T?` whose `T` is a reference - a string, pack, array, tuple, closure,
// enum, task, pointer - is that pointer, and null is the address 0. Every
// other `T?` (a number, a Bool, a Char, an erased `V?`) is a pair
// `{ bits, i1 present }` whose bits are those an erased slot holds for the
// value, so a concrete `Int?` and an erased `V?` share one representation.
// -----------------------------------------------------------------------

/** What a nullable holds when it holds something; `T??` is `T?`. */
IrType LlvmCodegen::nullableInner(const IrTypeNullable& type) { return IrTypes::optionalInner(type); }

/** True for a nullable that carries a presence flag beside its value's bits. */
bool LlvmCodegen::isFlagged(const IrType& type) {
    const IrTypeNullable* nullable = irAs<IrTypeNullable>(type);
    return nullable && !hasNullNiche(nullableInner(*nullable));
}

/**
 * True when storage declared [stored] holds a [concrete] value in a heap cell:
 * a 16-byte value, a vector or an optional that carries a flag where a type
 * parameter's eight-byte slot is. The cell is the slot's own, so whatever owns
 * the slot frees it; an absent optional's slot is null and has none.
 */
bool LlvmCodegen::heldInCell(const IrType& concrete, const IrType& stored) {
    return IrTypes::crossesInCell(concrete) && irIs<IrTypeAny>(stored);
}

/** True for a `T?`, [stored] so, that is a [concrete] whose value is in such a cell when there is one. */
bool LlvmCodegen::optionalOfCell(const IrType& concrete, const IrType& stored) {
    const IrTypeNullable* seen = irAs<IrTypeNullable>(concrete);
    const IrTypeNullable* slot = irAs<IrTypeNullable>(stored);
    return seen && slot && heldInCell(seen->inner, slot->inner);
}

/** True when the slots of a buffer or array declared [stored] hold [element] values in cells. */
bool LlvmCodegen::cellSlots(const IrType& element, const IrType& stored) {
    if (const IrTypeArray* array = irAs<IrTypeArray>(stored)) return heldInCell(element, array->element);
    if (const IrTypePointer* pointer = irAs<IrTypePointer>(stored)) return heldInCell(element, pointer->inner);
    return false;
}

/** True when no present value of [type] is the null address. */
bool LlvmCodegen::hasNullNiche(const IrType& type) { return IrTypes::hasNullNiche(type); }

/** True when a value of [type] can be null: a nullable, an erased value or an address. */
bool LlvmCodegen::mayBeNull(const IrType& type) { return irIs<IrTypeNullable>(type) || irIs<IrTypeAny>(type) || hasNullNiche(type); }

/** The LLVM type of a flagged nullable's bits: an erased slot, unless the value is wider. */
std::string LlvmCodegen::nullableBits(const IrTypeNullable& type) {
    IrType inner = nullableInner(type);
    return fitsErasedSlot(inner) ? "i8*" : mapType(inner);
}

/** A flagged nullable holding [value], a value of the nullable's own inner type. */
std::string LlvmCodegen::wrapPresent(const std::string& value, const IrTypeNullable& type) {
    IrType inner = nullableInner(type);
    std::string bits = fitsErasedSlot(inner) ? erasedBits(value, inner) : value;
    std::string pair = mapType(IrType(const_cast<IrTypeNullable*>(&type)));
    std::string first = nextTmp();
    emit("  " + first + " = insertvalue " + pair + " undef, " + nullableBits(type) + " " + bits + ", 0");
    std::string second = nextTmp();
    emit("  " + second + " = insertvalue " + pair + " " + first + ", i1 true, 1");
    return second;
}

/** Whether the flagged nullable [value] holds something. */
std::string LlvmCodegen::presentFlag(const std::string& value, const IrTypeNullable& type) {
    if (value == "zeroinitializer") return "false";
    std::string flag = nextTmp();
    emit("  " + flag + " = extractvalue " + mapType(IrType(const_cast<IrTypeNullable*>(&type))) + " " + value + ", 1");
    return flag;
}

/** What the flagged nullable [value] holds, as its inner type; meaningful only when present. */
std::string LlvmCodegen::heldValue(const std::string& value, const IrTypeNullable& type) {
    IrType inner = nullableInner(type);
    std::string bits = nextTmp();
    emit("  " + bits + " = extractvalue " + mapType(IrType(const_cast<IrTypeNullable*>(&type))) + " " + value + ", 0");
    return fitsErasedSlot(inner) ? fromErasedBits(bits, inner) : bits;
}

/**
 * The function that reads the flagged nullable [type] out of the cell an erased
 * slot holds it in - null when the slot is - or, with [make] set, that makes the
 * cell: a new one for each value present, null for none. The cell holds the
 * nullable's bits, as wide as they are.
 */
std::string LlvmCodegen::optionalCell(const IrTypeNullable& type, bool make) {
    std::string bits = nullableBits(type);
    std::string pair = "{ " + bits + ", i1 }";
    std::string suffix = bits == "i8*" ? "" : "_" + sanitizeName(bits);
    std::string read = "__azora_optional_read" + suffix;
    std::string made = "__azora_optional_cell" + suffix;
    if (optionalCells.add(bits)) {
        usesAllocatorRuntime = true;
        std::string size = str(std::max(8, sizeOfScalar(nullableInner(type))));
        deferredFunctions.push_back(trimIndent(R"LL(
define )LL" + pair + " @" + read + R"LL((i8* %cell) {
entry:
  %absent = icmp eq i8* %cell, null
  br i1 %absent, label %none, label %some
some:
  %typed = bitcast i8* %cell to )LL" + bits + R"LL(*
  %bits = load )LL" + bits + ", " + bits + R"LL(* %typed, align 8
  %held = insertvalue )LL" + pair + " undef, " + bits + R"LL( %bits, 0
  %value = insertvalue )LL" + pair + R"LL( %held, i1 true, 1
  ret )LL" + pair + R"LL( %value
none:
  ret )LL" + pair + R"LL( zeroinitializer
}
define i8* @)LL" + made + "(" + pair + R"LL( %value) {
entry:
  %present = extractvalue )LL" + pair + R"LL( %value, 1
  br i1 %present, label %some, label %none
some:
  %bits = extractvalue )LL" + pair + R"LL( %value, 0
  %cell = call i8* @__azora_alloc(i64 )LL" + size + R"LL()
  %typed = bitcast i8* %cell to )LL" + bits + R"LL(*
  store )LL" + bits + " %bits, " + bits + R"LL(* %typed, align 8
  ret i8* %cell
none:
  ret i8* null
}
)LL"));
    }
    return make ? made : read;
}

/** The flagged nullable [type] an erased slot's [cell] holds, null when the slot is. */
std::string LlvmCodegen::readOptionalCell(const std::string& cell, const IrTypeNullable& type) {
    if (cell == "null") return "zeroinitializer";
    std::string function = optionalCell(type, false);
    std::string value = nextTmp();
    emit("  " + value + " = call " + mapType(IrType(const_cast<IrTypeNullable*>(&type))) + " @" + function + "(i8* " + cell + ")");
    return value;
}

/** The flagged nullable [value] as an erased slot holds it: null, or the address of a new cell. */
std::string LlvmCodegen::makeOptionalCell(const std::string& value, const IrTypeNullable& type) {
    if (value == "zeroinitializer") return "null";
    std::string function = optionalCell(type, true);
    std::string cell = nextTmp();
    emit("  " + cell + " = call i8* @" + function + "(" + mapType(IrType(const_cast<IrTypeNullable*>(&type))) + " " + value + ")");
    return cell;
}

/** True for the `null` literal, which the IR spells as the erased name `__null`. */
bool LlvmCodegen::isNullLiteral(const IrExpr& expr) {
    const IrExprVar* var = as<IrExprVar>(expr);
    return var && var->name == "__null";
}

/** True for `String?`: the text's address, or null. */
bool LlvmCodegen::isNullableText(const IrType& type) {
    const IrTypeNullable* nullable = irAs<IrTypeNullable>(type);
    return nullable && irIs<IrTypeString>(nullableInner(*nullable));
}

/**
 * An array or a buffer is shared in place, so whoever reads it must agree on
 * how far apart its elements are. Erased code reads `Array<T>` in eight-byte
 * slots; a concrete array laid out at another width is rejected here rather
 * than miscompiled, until generic code is specialized (GENERICS_DIP §21.2). So
 * is a tuple whose parts such code would look for elsewhere, and a closure
 * whose `T!` parameter is wider than the slot such code would lend it.
 */
void LlvmCodegen::checkSharedElements(const IrType& from, const IrType& to) {
    if (!lengthOnlyArgument && !IrTypes::sameTupleSlots(from, to)) {
        fail("LLVM cannot share " + shown(from) + " as " + shown(to) + " yet: one keeps a flag beside an optional part " +
             "where the other has none; generic code is not specialized for " + shown(from) + " (GENERICS_DIP §21.2)");
    }
    const IrTypeFunction* fromCallable = irAs<IrTypeFunction>(from);
    const IrTypeFunction* toCallable = irAs<IrTypeFunction>(to);
    if (fromCallable && toCallable) {
        for (int32_t i : fromCallable->exclusive) {
            if (!lendsPlace(*fromCallable, i) || !lendsPlace(*toCallable, i)) continue;
            IrType written = parameterOf(*fromCallable, i);
            IrType place = parameterOf(*toCallable, i);
            int32_t own = sizeOfScalar(written);
            int32_t lent = sizeOfScalar(place);
            if (own == lent || (fitsErasedSlot(written) && fitsErasedSlot(place))) continue;
            fail("LLVM cannot share " + shown(from) + " as " + shown(to) + " yet: a place it writes is " + str(own) + " bytes where this code has " +
                 str(lent) + "; generic code is not specialized for " + shown(own > lent ? written : place) +
                 " (GENERICS_DIP §21.2)");
        }
    }
    const IrTypeArray* fromArray = irAs<IrTypeArray>(from);
    const IrTypeArray* toArray = irAs<IrTypeArray>(to);
    if (!fromArray || !toArray || lengthOnlyArgument) return;
    const IrType& held = fromArray->element;
    int32_t heldWidth = sizeOfScalar(held);
    int32_t readWidth = sizeOfScalar(toArray->element);
    if (heldWidth != readWidth) {
        fail("LLVM cannot share " + shown(from) + " as " + shown(to) + " yet: its elements are " + str(heldWidth) + " bytes apart where " +
             "this code reads " + str(readWidth) + "; generic code is not specialized for " + shown(held) + " (GENERICS_DIP §21.2)");
    }
}

/**
 * Converts at a nullable's boundary: wrapping a value, unwrapping one the
 * checker has proven present, and passing between the flagged and the pointer
 * forms. Null crosses as null in every direction. None when neither side is flagged.
 */
std::optional<std::string> LlvmCodegen::coerceNullable(const std::string& value, const IrType& from, const IrType& to) {
    bool fromFlagged = isFlagged(from);
    bool toFlagged = isFlagged(to);
    if (!fromFlagged && !toFlagged) return std::nullopt;
    if (toFlagged) {
        const IrTypeNullable& toNullable = irCast<IrTypeNullable>(to);
        if (fromFlagged) {
            const IrTypeNullable& fromNullable = irCast<IrTypeNullable>(from);
            IrType a = nullableInner(fromNullable);
            IrType b = nullableInner(toNullable);
            // An erased `T?` whose `T` is itself an optional (`Int?`): what it holds is that optional's cell.
            if (irIs<IrTypeAny>(a) != irIs<IrTypeAny>(b)) {
                const IrTypeNullable& concrete = irIs<IrTypeAny>(a) ? toNullable : fromNullable;
                if (IrTypes::optionalInCell(concrete.inner)) return coerceCellOptional(value, fromNullable, toNullable);
            }
            // Erased and concrete code agree on the bits; only a change of number converts what is held.
            if (mapType(from) == mapType(to) && (irEquals(a, b) || irIs<IrTypeAny>(a) || irIs<IrTypeAny>(b))) return value;
            std::string present = presentFlag(value, fromNullable);
            std::string held = heldValue(value, fromNullable);
            std::string numeric;
            if (heldInCell(b, a) || heldInCell(a, b)) {
                // A 16-byte value and its cell: read or made only when there
                // is a value - an empty optional's slot points at nothing.
                std::string entry = currentBlock;
                std::string convert = nextLabel("optional.cell");
                std::string done = nextLabel("optional.cell.done");
                emitTerminator("  br i1 " + present + ", label %" + convert + ", label %" + done);
                startBlock(convert);
                std::string converted = coerceNumeric(held, a, b);
                std::string end = currentBlock;
                emitTerminator("  br label %" + done);
                startBlock(done);
                numeric = nextTmp();
                emit("  " + numeric + " = phi " + mapType(b) + " [ " + converted + ", %" + end + " ], [ " + defaultValue(b) + ", %" + entry + " ]");
            } else {
                numeric = coerceNumeric(held, a, b);
            }
            std::string converted = wrapPresent(numeric, toNullable);
            std::string chosen = nextTmp();
            emit("  " + chosen + " = select i1 " + present + ", " + mapType(to) + " " + converted + ", " + mapType(to) + " zeroinitializer");
            return chosen;
        }
        if (irIs<IrTypeNullable>(from)) {
            // A pointer-form nullable (`String?`) entering an erased `V?`.
            std::string pointer = coerceNumeric(value, from, IrTypes::any());
            std::string present = nextTmp();
            emit("  " + present + " = icmp ne i8* " + pointer + ", null");
            std::string inner = coerceNumeric(pointer, IrTypes::any(), nullableInner(toNullable));
            std::string wrapped = wrapPresent(inner, toNullable);
            std::string chosen = nextTmp();
            emit("  " + chosen + " = select i1 " + present + ", " + mapType(to) + " " + wrapped + ", " + mapType(to) + " zeroinitializer");
            return chosen;
        }
        // The null literal, and the null an erased slot is given for "no value".
        if (irIs<IrTypeAny>(from) && value == "null") return std::string("zeroinitializer");
        if (heldInCell(to, from)) return readOptionalCell(value, toNullable);
        std::string inner = coerceNumeric(value, from, nullableInner(toNullable));
        return wrapPresent(inner, toNullable);
    }
    const IrTypeNullable& fromNullable = irCast<IrTypeNullable>(from);
    std::string held = heldValue(value, fromNullable);
    if (irIs<IrTypeNullable>(to)) {
        // A flagged nullable leaving as a pointer-form one: its bits, or null.
        std::string pointer = coerceNumeric(held, nullableInner(fromNullable), IrTypes::any());
        std::string present = presentFlag(value, fromNullable);
        std::string chosen = nextTmp();
        emit("  " + chosen + " = select i1 " + present + ", i8* " + pointer + ", i8* null");
        return coerceNumeric(chosen, IrTypes::any(), to);
    }
    if (heldInCell(from, to)) return makeOptionalCell(value, fromNullable);
    if (irIs<IrTypeAny>(to)) {
        fail("LLVM cannot pass " + toString(from) + " through an erased slot yet: its null needs a flag the eight-byte slot has no room for");
    }
    // Proven present by the checker (a narrowed `x`): what it holds.
    return coerceNumeric(held, nullableInner(fromNullable), to);
}

/**
 * [value] between an erased `T?` and what it is where `T` is an optional held in
 * a cell (`Int??`, which is `Int?`): a value present is one whose cell the
 * erased side holds, and an absent one is null on either side.
 */
std::string LlvmCodegen::coerceCellOptional(const std::string& value, const IrTypeNullable& from, const IrTypeNullable& to) {
    if (value == "zeroinitializer") return value;
    if (irIs<IrTypeAny>(nullableInner(from))) return readOptionalCell(heldValue(value, from), to);
    std::string cell = makeOptionalCell(value, from);
    std::string first = nextTmp();
    emit("  " + first + " = insertvalue " + mapType(IrType(const_cast<IrTypeNullable*>(&to))) + " undef, i8* " + cell + ", 0");
    std::string pair = nextTmp();
    emit("  " + pair + " = insertvalue " + mapType(IrType(const_cast<IrTypeNullable*>(&to))) + " " + first + ", i1 " +
         presentFlag(value, from) + ", 1");
    return pair;
}

std::string LlvmCodegen::mapType(const IrType& type) {
    switch (type.kind()) {
    // An integer's width is its LLVM type: `Int<7>` is `i7` and `Byte` is `i8`.
    // Signedness belongs to the instructions, not the type.
    case IrTypeKind::Integer: return "i" + str(irCast<IrTypeInteger>(type).bits);
    case IrTypeKind::Half: return "half";
    case IrTypeKind::Quad: return "fp128";
    case IrTypeKind::Double: return "double";
    // A SIMD vector is LLVM's own vector type; LLVM chooses the target's instructions.
    case IrTypeKind::Vector: {
        const IrTypeVector& vector = irCast<IrTypeVector>(type);
        return "<" + str(vector.lanes) + " x " + mapType(vector.element) + ">";
    }
    case IrTypeKind::Bool: return "i1";
    case IrTypeKind::String: return "i8*";
    // Unit is an i8 zero in storage and parameters; abiReturnType erases it from results.
    case IrTypeKind::Unit: return "i8";
    // No value has type Nothing; `void` is the only lowering a value-less type can have.
    case IrTypeKind::Nothing: return "void";
    // A Char is a Unicode code point.
    case IrTypeKind::Char: return "i32";
    case IrTypeKind::ISize:
    case IrTypeKind::USize: return "i64";  // pointer-width on every supported target
    case IrTypeKind::Float: return "float";
    case IrTypeKind::Any: return "i8*";
    case IrTypeKind::Array: return "i8*";
    case IrTypeKind::Map:
    case IrTypeKind::Set: return "i8*";
    case IrTypeKind::Function:
        // A foreign function is the address the loader answered, nothing more.
        if (irCast<IrTypeFunction>(type).isForeign) return "i8*";
        // Declared here, not only where a lambda is emitted, so that a struct
        // field of function type names a defined type.
        lateTypeDefinitions.add(CLOSURE_TYPE_DEFINITION);
        return "%azora.closure*";
    case IrTypeKind::Task:
        usesTaskRuntime = true;
        return "%azora.task*";
    case IrTypeKind::Tuple: return "i8*";
    case IrTypeKind::Variant: return "i8*";
    case IrTypeKind::Nullable:
        if (isFlagged(type)) return "{ " + nullableBits(irCast<IrTypeNullable>(type)) + ", i1 }";
        return "i8*";
    case IrTypeKind::Pointer: return "i8*";
    case IrTypeKind::Named: {
        const std::string& name = irCast<IrTypeNamed>(type).name;
        return structDefs.contains(name) ? "%struct." + sanitizeName(name) + "*" : "i8*";
    }
    case IrTypeKind::None: break;
    }
    AZORA_UNREACHABLE();
}

bool LlvmCodegen::isUnsigned(const IrType& type) {
    const IrTypeInteger* integer = irAs<IrTypeInteger>(type);
    return (integer && !integer->isSigned) || irIs<IrTypeUSize>(type);
}

/** A type-appropriate default/zero value, used for unreachable returns. */
std::string LlvmCodegen::defaultValue(const IrType& type) {
    if ((irIs<IrTypeNullable>(type) && isFlagged(type)) || irIs<IrTypeVector>(type)) return "zeroinitializer";
    if (IrTypes::isFloat(type)) return floatConst(0.0, type);
    switch (type.kind()) {
    case IrTypeKind::Bool: return "false";
    case IrTypeKind::String: return "null";
    case IrTypeKind::Unit: return "0";
    // Every pointer-shaped ABI value uses `null`: `i8* 0` is not valid IR.
    case IrTypeKind::Array:
    case IrTypeKind::Map:
    case IrTypeKind::Set:
    case IrTypeKind::Function:
    case IrTypeKind::Tuple:
    case IrTypeKind::Variant:
    case IrTypeKind::Nullable:
    case IrTypeKind::Pointer:
    case IrTypeKind::Named:
    case IrTypeKind::Any:
    case IrTypeKind::Task:
        return "null";
    default:
        return "0";
    }
}

/**
 * A float constant in LLVM's text form. A `Quad` is converted from [text] when
 * there is one: binary128 holds more than the Double in hand ever did.
 * Narrower types are exactly the Double, in LLVM's 64-bit hex form.
 */
std::string LlvmCodegen::floatConst(double value, const IrType& type, const std::optional<std::string>& text /*= std::nullopt*/) {
    if (irIs<IrTypeQuad>(type)) {
        std::optional<Binary128::Bits> exact = text ? Binary128::encode(*text) : std::nullopt;
        if (exact) return fp128Hex(exact->high, exact->low);
        return fp128Const(value);
    }
    // LLVM takes the 64-bit IEEE-754 hex for float and double constants alike
    // (a float's must be exactly representable, which holds for a value that
    // came from a float).
    uint64_t bits = irIs<IrTypeFloat>(type) ? std::bit_cast<uint64_t>((double)(float)value) : std::bit_cast<uint64_t>(value);
    return "0x" + hex16(bits);
}

/** Converts a binary64 value exactly into LLVM's 128-bit `0xL...` encoding. */
std::string LlvmCodegen::fp128Const(double value) {
    uint64_t bits = std::bit_cast<uint64_t>(value);
    uint64_t sign = bits & 0x8000000000000000ULL;
    int32_t exponent = (int32_t)((bits >> 52) & 0x7ff);
    uint64_t fraction = bits & 0x000fffffffffffffULL;

    int64_t quadExponent = 0;
    uint64_t quadHighFraction = 0;
    uint64_t quadLowFraction = 0;
    if (exponent == 0 && fraction == 0) {
        quadExponent = 0;
    } else if (exponent == 0) {
        int32_t leadingBit = 63 - std::countl_zero(fraction);
        quadExponent = leadingBit + 15309;  // leadingBit - 1074 + binary128 bias
        uint64_t remainder = fraction ^ (1ULL << leadingBit);
        int32_t shift = 112 - leadingBit;
        if (shift >= 64) {
            quadHighFraction = remainder << ((shift - 64) & 63);
            quadLowFraction = 0;
        } else {
            quadHighFraction = remainder >> ((64 - shift) & 63);
            quadLowFraction = remainder << (shift & 63);
        }
    } else if (exponent == 0x7ff) {
        quadExponent = 0x7fff;
        quadHighFraction = fraction >> 4;
        quadLowFraction = fraction << 60;
    } else {
        quadExponent = exponent - 1023 + 16383;
        quadHighFraction = fraction >> 4;
        quadLowFraction = fraction << 60;
    }
    return fp128Hex((int64_t)(sign | ((uint64_t)quadExponent << 48) | quadHighFraction), (int64_t)quadLowFraction);
}

/** The two words of a binary128 as LLVM writes them: the low word first. */
std::string LlvmCodegen::fp128Hex(int64_t high, int64_t low) { return "0xL" + hex16((uint64_t)low) + hex16((uint64_t)high); }

/** [name] with every UTF-16 unit that is neither a letter, a digit nor `_` replaced by `_`. */
std::string LlvmCodegen::sanitizeName(const std::string& name) {
    bool ascii = true;
    for (char c : name) {
        if ((unsigned char)c >= 0x80) {
            ascii = false;
            break;
        }
    }
    if (ascii) {
        std::string out = name;
        for (char& c : out) {
            if (!isLetterOrDigit((char16_t)(unsigned char)c) && c != '_') c = '_';
        }
        return out;
    }
    std::u16string units = decodeWtf8(name);
    for (char16_t& c : units) {
        if (!isLetterOrDigit(c) && c != u'_') c = u'_';
    }
    return encodeUtf8(units);
}

std::string LlvmCodegen::nextTmp() { return "%t" + str(tmpCounter++); }

std::string LlvmCodegen::nextLabel(const std::string& prefix) { return prefix + "." + str(labelCounter++); }

/**
 * The address of the constant holding [value], made on first use. It is odd,
 * where text built at run time starts at a multiple of 16: that is how the two
 * are told apart when an owner of either is one more (`__azora_text_keep`) or
 * one less (`__azora_free`).
 */
std::string LlvmCodegen::addTextConstant(const std::string& value) {
    auto found = textConstantNames.find(value);
    if (found == textConstantNames.end()) {
        std::string name = "@.text." + str((long long)textConstants.size());
        textConstants.emplace_back(name, value);
        found = textConstantNames.emplace(value, name).first;
    }
    std::string type = "<{ i8, [" + str((long long)utf8BytesReplacingLoneSurrogates(value).size() + 1) + " x i8] }>";
    return "getelementptr (" + type + ", " + type + "* " + found->second + ", i64 0, i32 1, i64 0)";
}

/**
 * What a value of an enum is: the address of its variant's name, which is text
 * like any other constant's. Two values are the same variant where the address
 * is the same, so a program made of several modules has the name once: the
 * linker keeps one of the constants of that symbol.
 */
std::string LlvmCodegen::addVariantName(const std::string& variant) {
    static const char* const digits = "0123456789ABCDEF";
    std::string symbol = "@__azora_variant.";
    for (char c : variant) {
        unsigned v = (unsigned char)c;
        if (v < 0x80 && (isLetterOrDigit((char16_t)v) || c == '_')) {
            symbol += c;
        } else {
            symbol += '$';
            symbol += digits[v >> 4];
            symbol += digits[v & 0xF];
        }
    }
    variantNames.set(symbol, variant);
    std::string type = "<{ i8, [" + str((long long)utf8BytesReplacingLoneSurrogates(variant).size() + 1) + " x i8] }>";
    return "getelementptr (" + type + ", " + type + "* " + symbol + ", i64 0, i32 1, i64 0)";
}

/** [s]'s UTF-8 bytes as an LLVM `c"..."` body: `\`, `"` and bytes outside 32..126 as `\XX`. */
std::string LlvmCodegen::escapeForLlvm(const std::string& s) {
    static const char* const digits = "0123456789ABCDEF";
    std::string bytes = utf8BytesReplacingLoneSurrogates(s);
    std::string out;
    out.reserve(bytes.size());
    for (char c : bytes) {
        unsigned v = (unsigned char)c;
        if (v == '\\' || v == '"' || v < 32 || v > 126) {
            out += '\\';
            out += digits[v >> 4];
            out += digits[v & 0xF];
        } else {
            out += c;
        }
    }
    return out;
}

void LlvmCodegen::startBlock(const std::string& label) {
    line(label + ":");
    currentBlock = label;
    terminated = false;
}

void LlvmCodegen::emitTerminator(const std::string& text) {
    if (!terminated) {
        out += text;
        out += '\n';
        terminated = true;
    }
}

namespace {

/**
 * Whether [text] loads or stores a value that holds a vector without stating
 * its alignment. LLVM would take a vector's own (16 or 32 bytes), but a vector
 * in memory is only 8-byte aligned: an array's elements follow its 8-byte
 * length, and a heap cell is 8-byte aligned.
 */
bool vectorAccessWithoutAlignment(const std::string& text) {
    size_t at = text.find("= load ");
    if (at != std::string::npos) {
        at += 7;
    } else if (text.rfind("  store ", 0) == 0) {
        at = 8;
    } else {
        return false;
    }
    if (at >= text.size() || (text[at] != '<' && text[at] != '{') || text.find(", align ") != std::string::npos) return false;
    // The accessed type: up to its closing bracket, then any `*` making it a pointer to one.
    int depth = 0;
    size_t end = at;
    for (; end < text.size(); end++) {
        if (text[end] == '<' || text[end] == '{') depth++;
        if (text[end] == '>' || text[end] == '}') depth--;
        if (depth == 0) break;
    }
    if (end + 1 < text.size() && text[end + 1] == '*') return false;
    return text.find('<', at) <= end && text.substr(at, end - at).find(" x ") != std::string::npos;
}

}  // namespace

void LlvmCodegen::emit(const std::string& text) {
    // What the access is tagged with comes last.
    bool unaligned = vectorAccessWithoutAlignment(text);
    size_t tag = unaligned ? std::min(text.find(", !"), text.size()) : text.size();
    out.append(text, 0, tag);
    if (unaligned) out += ", align 8";
    out.append(text, tag, std::string::npos);
    out += '\n';
}

void LlvmCodegen::line(const std::string& text) {
    out += text;
    out += '\n';
}

}  // namespace azora
