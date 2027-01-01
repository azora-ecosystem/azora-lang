// LlvmCodegen: scalar sizes, numeric coercion, struct and slot
// construction, field addressing, and the `std.os` / `std.filesystem` and libm
// bridge bodies.
#include "backend/llvm_codegen.h"

#include <algorithm>

#include "base/collections.h"
#include "base/failure.h"
#include "base/numbers.h"
#include "base/text.h"
#include "ir/mangling.h"

#include <map>

namespace azora {

namespace {

bool isIntegerOf(const IrType& type, int32_t bits, bool isSigned) {
    const IrTypeInteger* integer = irAs<IrTypeInteger>(type);
    return integer && integer->bits == bits && integer->isSigned == isSigned;
}

int libmArityOf(const std::string& name) {
    static const OrderedMap<std::string, int> table = [] {
        OrderedMap<std::string, int> m;
        for (const char* n : {"sin", "cos", "tan", "asin", "acos", "atan"}) m.set(n, 1);
        m.set("atan2", 2);
        for (const char* n : {"sinh", "cosh", "tanh", "sqrt", "cbrt"}) m.set(n, 1);
        m.set("hypot", 2);
        for (const char* n : {"log", "log2", "log10", "exp", "exp2"}) m.set(n, 1);
        m.set("pow", 2);
        for (const char* n : {"floor", "ceil", "trunc", "round", "fabs"}) m.set(n, 1);
        for (const char* n : {"fmod", "fmin", "fmax"}) m.set(n, 2);
        return m;
    }();
    const int* arity = table.get(name);
    return arity ? *arity : -1;
}

}  // namespace

// -----------------------------------------------------------------------
// Aggregate lowering (structs & arrays)
//
// Structs are heap-allocated and passed around as `%struct.T*`. Arrays are
// heap buffers with an i64 length header followed by the packed elements.
// -----------------------------------------------------------------------

/** The byte size of a scalar/pointer LLVM value of IR type [type]. */
int32_t LlvmCodegen::sizeOfScalar(const IrType& type) {
    if (irIs<IrTypeNullable>(type) && isFlagged(type)) {
        // `{ bits, i1 }`: the flag pads out to the bits' own alignment. Anything narrower than a pointer is held as one's bits.
        return 2 * std::max(8, sizeOfScalar(nullableInner(irCast<IrTypeNullable>(type))));
    }
    if (const IrTypeVector* vector = irAs<IrTypeVector>(type)) return vector->lanes * IrTypes::laneBytes(type);
    std::string mapped = mapType(type);
    if (mapped == "i1" || mapped == "i8") return 1;
    if (mapped == "i16" || mapped == "half") return 2;
    if (mapped == "i32" || mapped == "float") return 4;
    if (mapped == "i128" || mapped == "fp128") return 16;
    return 8;  // i64, double, and all pointers
}

bool LlvmCodegen::isNumericLike(const IrType& t) { return IrTypes::isInteger(t) || IrTypes::isFloat(t) || irIs<IrTypeChar>(t); }

/** The common type two numeric operands widen to (wider float wins, else wider int). */
IrType LlvmCodegen::commonNumeric(const IrType& a, const IrType& b) {
    if (irEquals(a, b)) return a;
    bool aFloat = IrTypes::isFloat(a);
    bool bFloat = IrTypes::isFloat(b);
    if (aFloat || bFloat) {
        if (irIs<IrTypeQuad>(a) || irIs<IrTypeQuad>(b)) return IrTypes::quad();
        if (irIs<IrTypeDouble>(a) || irIs<IrTypeDouble>(b)) return IrTypes::doubleType();
        return IrTypes::floatType();
    }
    return integerBitWidth(a) >= integerBitWidth(b) ? a : b;
}

int32_t LlvmCodegen::integerBitWidth(const IrType& type) {
    if (const IrTypeInteger* integer = irAs<IrTypeInteger>(type)) return integer->bits;
    return parseIntStrict(removePrefix(mapType(type), "i"), 10);
}

/** Whether a value of type [from], a pack, reaches type [to], a spec it implements or an optional one, through a view of it. */
bool LlvmCodegen::seenThroughView(const IrType& from, const IrType& to) {
    const IrTypeNullable* optional = irAs<IrTypeNullable>(to);
    const IrTypeNamed* toNamed = irAs<IrTypeNamed>(optional ? optional->inner : to);
    const IrTypeNamed* fromNamed = irAs<IrTypeNamed>(from);
    return !irEquals(from, to) && toNamed && specDispatch.contains(toNamed->name) && fromNamed && specTypeIds.contains(fromNamed->name);
}

/**
 * [arg] when it is a pack seen through a spec, given to [parameter], a type
 * parameter's erased slot: the call bound the type parameter to that spec.
 */
const IrExprNumCast* LlvmCodegen::viewAtErased(const IrExpr& arg, const IrType& parameter) {
    const IrExprNumCast* view = as<IrExprNumCast>(arg);
    return view && irIs<IrTypeAny>(parameter) && seenThroughView(typeOf(view->value), view->type) ? view : nullptr;
}

/** Writes the view of [value], a pack, into the 16 bytes at [view]: its type id, then its address. */
void LlvmCodegen::storeSpecView(const std::string& view, const std::string& value, const IrType& from) {
    std::string tidPtr = nextTmp();
    emit("  " + tidPtr + " = bitcast i8* " + view + " to i32*");
    // Tasks may form the same view concurrently. Each writes the same two words.
    emit("  store atomic i32 " + str(*specTypeIds.get(irCast<IrTypeNamed>(from).name)) + ", i32* " + tidPtr + " unordered, align 4");
    std::string slotRaw = nextTmp();
    emit("  " + slotRaw + " = getelementptr i8, i8* " + view + ", i64 8");
    std::string slot = nextTmp();
    emit("  " + slot + " = bitcast i8* " + slotRaw + " to i8**");
    std::string dataI8 = nextTmp();
    emit("  " + dataI8 + " = bitcast " + mapType(from) + " " + value + " to i8*");
    emit("  store atomic i8* " + dataI8 + ", i8** " + slot + " unordered, align 8");
}

/** Whether a value of [type] is a spec's, a view whose type id says which pack it shows. */
bool LlvmCodegen::isSpecValue(const IrType& type) {
    const IrTypeNamed* named = irAs<IrTypeNamed>(type);
    return named && specDispatch.contains(named->name);
}

/**
 * `value is P` for a [check] whose value is a spec's: whether the type id of
 * its view is that of one of the packs the check names.
 */
std::string LlvmCodegen::emitSpecIsCheck(const IrExprCall& check) {
    std::string view = emitExpr(at(check.args, 0));
    std::string tidPtr = nextTmp();
    emit("  " + tidPtr + " = bitcast i8* " + view + " to i32*");
    std::string tid = nextTmp();
    emit("  " + tid + " = load atomic i32, i32* " + tidPtr + " unordered, align 4");
    std::string passes = "false";
    for (size_t i = 1; i < check.args.size(); i++) {
        const int32_t* id = specTypeIds.get(cast<IrExprStringLiteral>(check.args[i]).value);
        if (!id) continue;
        std::string same = nextTmp();
        emit("  " + same + " = icmp eq i32 " + tid + ", " + str(*id));
        if (passes == "false") {
            passes = same;
            continue;
        }
        std::string either = nextTmp();
        emit("  " + either + " = or i1 " + passes + ", " + same);
        passes = either;
    }
    return passes;
}

/**
 * Coerces argument [value] to the parameter type [to]. A callee that
 * [looksOnly] is done with a spec's view when it returns, so the view is this
 * frame's and the pack it shows stays its owner's. Any other callee may keep
 * the view, which then lives in the pack itself.
 */
std::string LlvmCodegen::emitArgument(const std::string& value, const IrType& from, const IrType& to, bool looksOnly) {
    if (!looksOnly || !seenThroughView(from, to)) return coerceNumeric(value, from, to);
    std::string slot = emitEntrySlot("[2 x i64]");
    std::string view = nextTmp();
    emit("  " + view + " = bitcast [2 x i64]* " + slot + " to i8*");
    storeSpecView(view, value, from);
    return view;
}

/** [argument] for the parameter type [to], as emitArgument does; see emitBranchViews for an `if` that chooses among packs. */
std::string LlvmCodegen::emitArgumentOf(const IrExpr& argument, const IrType& to, bool looksOnly) {
    if (!looksOnly || !viewedInBranches(argument, to)) return emitArgument(emitExpr(argument), typeOf(argument), to, looksOnly);
    std::string slot = emitEntrySlot("[2 x i64]");
    std::string view = nextTmp();
    emit("  " + view + " = bitcast [2 x i64]* " + slot + " to i8*");
    return emitBranchViews(argument, to, view);
}

/** Whether [value] is an `if` of the spec [to] one of whose branches is a pack, which it sees through a view. */
bool LlvmCodegen::viewedInBranches(const IrExpr& value, const IrType& to) {
    const IrExprIfExpr* choice = as<IrExprIfExpr>(value);
    if (!choice || !irEquals(choice->type, to)) return false;
    for (const IrExpr* branch : {&choice->thenExpr, &choice->elseExpr}) {
        if (seenThroughView(typeOf(*branch), to) || viewedInBranches(*branch, to)) return true;
    }
    return false;
}

/**
 * [value], an `if` of the spec [to] whose branches are packs, for a callee that
 * only looks: the branch that runs writes the view of its pack into [view], a
 * slot of this frame, as emitArgument does for a single pack. A branch that is
 * already of the spec is given as it is.
 */
std::string LlvmCodegen::emitBranchViews(const IrExpr& value, const IrType& to, const std::string& view) {
    if (seenThroughView(typeOf(value), to)) {
        storeSpecView(view, emitExpr(value), typeOf(value));
        return view;
    }
    if (!viewedInBranches(value, to)) return coerceNumeric(emitExpr(value), typeOf(value), to);
    const IrExprIfExpr& choice = cast<IrExprIfExpr>(value);
    std::string cond = emitExpr(choice.condition);
    std::string thenLabel = nextLabel("ifx_then");
    std::string elseLabel = nextLabel("ifx_else");
    std::string endLabel = nextLabel("ifx_end");
    emitTerminator("  br i1 " + cond + ", label %" + thenLabel + ", label %" + elseLabel);
    std::vector<std::pair<std::string, std::string>> incoming;
    for (const auto& [label, branch] : {std::pair{thenLabel, &choice.thenExpr}, std::pair{elseLabel, &choice.elseExpr}}) {
        startBlock(label);
        std::string chosen = emitBranchViews(*branch, to, view);
        if (terminated) continue;
        incoming.emplace_back(chosen, currentBlock);
        emitTerminator("  br label %" + endLabel);
    }
    startBlock(endLabel);
    if (incoming.empty()) {
        emitTerminator("  unreachable");
        return defaultValue(to);
    }
    std::string tmp = nextTmp();
    std::string arms;
    for (size_t i = 0; i < incoming.size(); i++) {
        if (i > 0) arms += ", ";
        arms += "[ " + incoming[i].first + ", %" + incoming[i].second + " ]";
    }
    emit("  " + tmp + " = phi " + mapType(to) + " " + arms);
    return tmp;
}

/** Coerces a [value] of IR type [from] to IR type [to]. */
std::string LlvmCodegen::coerceNumeric(const std::string& value, const IrType& from, const IrType& to) {
    if (irEquals(from, to)) return value;
    if (irIs<IrTypeVector>(from) && irIs<IrTypeVector>(to)) return emitVectorCast(value, from, to);
    if (std::optional<std::string> nullable = coerceNullable(value, from, to)) return *nullable;
    checkSharedElements(from, to);
    // Upcast a concrete `pack` to a spec it implements: box into a fat pointer
    // `{ i32 typeId, i8* data }`.
    if (seenThroughView(from, to)) {
        // The view resides in the pack. Its marker lets an owning spec
        // destroy the pack through the same address that a borrow uses.
        const IrTopLevelStruct& def = **structDefs.get(irCast<IrTypeNamed>(from).name);
        std::string st = removeSuffix(mapType(from), "*");
        std::string marker = nextTmp();
        emit("  " + marker + " = getelementptr " + st + ", " + st + "* " + value + ", i32 0, i32 " +
             str(def.isUnion ? 1 : (int32_t)def.fields.size()) + ", i32 0");
        emit("  store atomic i64 -1, i64* " + marker + " unordered, align 8");
        std::string slot = nextTmp();
        emit("  " + slot + " = getelementptr i64, i64* " + marker + ", i64 1");
        std::string box = nextTmp();
        emit("  " + box + " = bitcast i64* " + slot + " to i8*");
        storeSpecView(box, value, from);
        return box;
    }
    // What a view shows, once its type id was found to be that pack's (see typeAnswer).
    if (const IrTypeNamed* pack = irAs<IrTypeNamed>(to); pack && isSpecValue(from) && specTypeIds.contains(pack->name)) {
        std::string slot = nextTmp();
        emit("  " + slot + " = getelementptr i8, i8* " + value + ", i64 8");
        std::string typed = nextTmp();
        emit("  " + typed + " = bitcast i8* " + slot + " to " + mapType(to) + "*");
        std::string shown = nextTmp();
        emit("  " + shown + " = load atomic " + mapType(to) + ", " + mapType(to) + "* " + typed + " unordered, align 8");
        return shown;
    }
    std::string ft = mapType(from);
    std::string tt = mapType(to);
    if (ft == tt) return value;
    bool fromInt = IrTypes::isInteger(from) || irIs<IrTypeChar>(from) || irIs<IrTypeBool>(from);
    bool toInt = IrTypes::isInteger(to) || irIs<IrTypeChar>(to) || irIs<IrTypeBool>(to);
    bool fromFloat = IrTypes::isFloat(from);
    bool toFloat = IrTypes::isFloat(to);
    bool fromPtr = endsWith(ft, "*");
    bool toPtr = endsWith(tt, "*");

    // A 16-byte scalar or a vector crosses an erased slot in a cell of its own.
    if (sizeOfScalar(from) >= 16 && !fromPtr && isErasedSlot(to)) {
        std::string cell = emitHeapAlloc(str((long long)sizeOfScalar(from)));
        std::string typed = nextTmp();
        emit("  " + typed + " = bitcast i8* " + cell + " to " + ft + "*");
        emit("  store " + ft + " " + value + ", " + ft + "* " + typed);
        if (tt == "i8*") return cell;
        std::string cast = nextTmp();
        emit("  " + cast + " = bitcast i8* " + cell + " to " + tt);
        return cast;
    }
    if (sizeOfScalar(to) >= 16 && !toPtr && isErasedSlot(from)) {
        std::string cell = value;
        if (ft != "i8*") {
            cell = nextTmp();
            emit("  " + cell + " = bitcast " + ft + " " + value + " to i8*");
        }
        std::string typed = nextTmp();
        emit("  " + typed + " = bitcast i8* " + cell + " to " + tt + "*");
        std::string loaded = nextTmp();
        emit("  " + loaded + " = load " + tt + ", " + tt + "* " + typed);
        return loaded;
    }
    // Pointer <-> integer (FFI).
    if (fromPtr && toInt) {
        std::string t = nextTmp();
        emit("  " + t + " = ptrtoint " + ft + " " + value + " to " + tt);
        return t;
    }
    if (fromInt && toPtr) {
        std::string t = nextTmp();
        emit("  " + t + " = inttoptr " + ft + " " + value + " to " + tt);
        return t;
    }
    if (fromPtr && toPtr) {
        std::string t = nextTmp();
        emit("  " + t + " = bitcast " + ft + " " + value + " to " + tt);
        return t;
    }
    // Float <-> pointer: a float travels as its own bit pattern.
    if (fromFloat && toPtr) {
        int32_t width = sizeOfScalar(from) * 8;
        std::string bits = nextTmp();
        emit("  " + bits + " = bitcast " + ft + " " + value + " to i" + str(width));
        std::string wide = bits;
        if (width != 64) {
            wide = nextTmp();
            emit("  " + wide + " = zext i" + str(width) + " " + bits + " to i64");
        }
        std::string t = nextTmp();
        emit("  " + t + " = inttoptr i64 " + wide + " to " + tt);
        return t;
    }
    if (fromPtr && toFloat) {
        int32_t width = sizeOfScalar(to) * 8;
        std::string wide = nextTmp();
        emit("  " + wide + " = ptrtoint " + ft + " " + value + " to i64");
        std::string bits = wide;
        if (width != 64) {
            bits = nextTmp();
            emit("  " + bits + " = trunc i64 " + wide + " to i" + str(width));
        }
        std::string t = nextTmp();
        emit("  " + t + " = bitcast i" + str(width) + " " + bits + " to " + tt);
        return t;
    }
    bool fromQuad = irIs<IrTypeQuad>(from);
    bool toQuad = irIs<IrTypeQuad>(to);
    if (toQuad && (fromInt || (fromFloat && !fromQuad))) return convertToQuad(value, from);
    if (fromQuad && (toInt || (toFloat && !toQuad))) return convertFromQuad(value, to);
    std::string inst;
    if (fromInt && toFloat) {
        inst = isUnsigned(from) ? "uitofp" : "sitofp";
    } else if (fromFloat && toInt) {
        // Truncated and saturated to the integer's range, NaN being 0, as on every target.
        static const std::map<std::string, std::string> suffixes = {{"half", "f16"}, {"float", "f32"}, {"double", "f64"}};
        std::string sat = std::string(isUnsigned(to) ? "llvm.fptoui.sat." : "llvm.fptosi.sat.") + tt + "." + suffixes.at(ft);
        return callIntrinsic(tt, sat, {value}, {ft});
    } else if (fromInt && toInt) {
        int32_t fw = integerBitWidth(from);
        int32_t tw = integerBitWidth(to);
        if (fw < tw) {
            inst = isUnsigned(from) ? "zext" : "sext";
        } else if (fw > tw) {
            inst = "trunc";
        } else {
            return value;
        }
    } else if (fromFloat && toFloat) {
        int32_t fw = sizeOfScalar(from);
        int32_t tw = sizeOfScalar(to);
        if (fw < tw) {
            inst = "fpext";
        } else if (fw > tw) {
            inst = "fptrunc";
        } else {
            return value;
        }
    } else {
        return value;  // non-numeric - leave as-is
    }
    std::string tmp = nextTmp();
    emit("  " + tmp + " = " + inst + " " + ft + " " + value + " to " + tt);
    return tmp;
}

std::string LlvmCodegen::foreachIndexName(const std::string& elem) { return "__foreach_idx_" + elem; }

/** Widens an index value to i64 for getelementptr. */
std::string LlvmCodegen::indexToI64(const std::string& value, const IrType& type) {
    if (mapType(type) == "i64") return value;
    std::string t = nextTmp();
    std::string inst = isUnsigned(type) || irIs<IrTypeChar>(type) ? "zext" : "sext";
    emit("  " + t + " = " + inst + " " + mapType(type) + " " + value + " to i64");
    return t;
}

/** `Name(args)` -> malloc + field stores; the value is the typed pointer. */
std::string LlvmCodegen::emitStructCtor(const IrExprStructCtor& expr) {
    // Slot (tagged-union) instance: `[ i8* tag, i64 payload… ]` on the heap.
    if (!expr.fieldNames.empty() && expr.fieldNames[0] == "__tag") return emitSlotCtor(expr);
    const IrTopLevelStruct* const* found = structDefs.get(expr.name);
    if (!found) fail("LLVM has no layout for pack '" + expr.name + "'");
    const IrTopLevelStruct& def = **found;
    std::string st = "%struct." + sanitizeName(expr.name);

    // Evaluate constructor arguments first (source order).
    size_t start = constructionOwners.size();
    std::vector<std::pair<std::string, IrType>> argVals;
    // A plain pack given to a field that holds it itself, by its contents.
    std::unordered_map<size_t, KeptElement> placed;
    try {
        for (size_t i = 0; i < expr.args.size(); i++) {
            const IrExpr& argument = expr.args[i];
            auto field = std::find_if(def.fields.begin(), def.fields.end(), [&](const IrField& f) { return i < expr.fieldNames.size() && f.name == expr.fieldNames[i]; });
            if (field != def.fields.end() && standsInPack(def, *field)) {
                KeptElement kept = emitKept(argument, field->type);
                releaseKept(kept, field->type);
                kept.owned = false;
                placed.emplace(i, kept);
                argVals.emplace_back("", field->type);
                continue;
            }
            std::string value = emitExpr(argument);
            IrType argumentType = typeOf(argument);
            const IrTypeNullable* nullable = irAs<IrTypeNullable>(argumentType);
            IrType type = nullable ? nullable->inner : argumentType;
            const IrExprCall* call = as<IrExprCall>(argument);
            if (field == def.fields.end() || !field->ownsValue) {
                argVals.emplace_back(value, argumentType);
                continue;
            }
            if (isOwnedBlock(type) ||
                (irIs<IrTypePointer>(type) && call && (call->name == "__alloc" || call->name == "__allocBuffer" || call->name == "__take"))) {
                constructionOwners.emplace_back(value, argumentType);
            }
            argVals.emplace_back(value, argumentType);
        }
    } catch (...) {
        while (constructionOwners.size() > start) constructionOwners.pop_back();
        throw;
    }
    while (constructionOwners.size() > start) constructionOwners.pop_back();

    IrType referring = irIs<IrTypeNamed>(expr.type) ? expr.type : IrType(make(arena, IrTypeNamed{expr.name, {}, {}}));
    const IrTypeNamed& referringNamed = irCast<IrTypeNamed>(referring);

    // sizeof via the getelementptr-on-null idiom (target independent).
    std::string sizeGep = nextTmp();
    emit("  " + sizeGep + " = getelementptr " + st + ", " + st + "* null, i32 1");
    std::string size = nextTmp();
    emit("  " + size + " = ptrtoint " + st + "* " + sizeGep + " to i64");
    std::string raw = emitHeapAlloc(size);
    std::string ptr = nextTmp();
    emit("  " + ptr + " = bitcast i8* " + raw + " to " + st + "*");
    if (!def.isUnion) registerNamedDrop(raw, referringNamed);

    if (def.isUnion) {
        // Exactly one member is initialized.
        std::optional<std::string> fieldName;
        if (!expr.fieldNames.empty()) fieldName = expr.fieldNames[0];
        int32_t fi = -1;
        for (size_t i = 0; i < def.fields.size(); i++) {
            if (fieldName && def.fields[i].name == *fieldName) {
                fi = (int32_t)i;
                break;
            }
        }
        if (fi >= 0 && !argVals.empty()) {
            const IrField& field = def.fields[(size_t)fi];
            std::string ft = mapType(field.type);
            const auto& [rawVal, argType] = argVals[0];
            std::string slot = nextTmp();
            emit("  " + slot + " = getelementptr " + st + ", " + st + "* " + ptr + ", i32 0, i32 0");
            std::string cast = nextTmp();
            emit("  " + cast + " = bitcast " + mapType(widestMember(def)) + "* " + slot + " to " + ft + "*");
            std::string stored = coerceNumeric(rawVal, argType, field.type);
            emit("  store " + ft + " " + stored + ", " + ft + "* " + cast);
        }
        return ptr;
    }

    for (size_t i = 0; i < expr.fieldNames.size(); i++) {
        if (i >= argVals.size()) break;
        const std::string& fieldName = expr.fieldNames[i];
        int32_t fi = -1;
        for (size_t k = 0; k < def.fields.size(); k++) {
            if (def.fields[k].name == fieldName) {
                fi = (int32_t)k;
                break;
            }
        }
        if (fi < 0) continue;  // metadata field not in the layout
        const IrField& field = def.fields[(size_t)fi];
        const auto& [rawVal, argType] = argVals[i];
        std::string ft = mapType(field.type);
        if (auto kept = placed.find(i); kept != placed.end()) {
            std::string place = nextTmp();
            emit("  " + place + " = getelementptr " + st + ", " + st + "* " + ptr + ", i32 0, i32 " + str(fi));
            emitFieldContents(FieldPtr{place, field.type, ft, "", true}, kept->second);
            continue;
        }
        // The constructed type's own arguments say what a generic field really holds.
        IrType concrete = concreteFieldType(def, fi, referringNamed);
        std::string value = coerceToField(rawVal, argType, concrete, field.type);
        IrType owningType = ownershipFieldType(def, fi, referringNamed);
        if (field.ownsValue) {
            if (const IrTypeArray* a = irAs<IrTypeArray>(owningType); a && !a->lent) registerArrayDrop(value, a->element);
        }
        std::string fp = nextTmp();
        emit("  " + fp + " = getelementptr " + st + ", " + st + "* " + ptr + ", i32 0, i32 " + str(fi));
        emit("  store " + ft + " " + value + ", " + ft + "* " + fp + dataTag(field.type));
    }
    return ptr;
}

/**
 * A slot instance: heap block `[ i8* tag, i64 p0, i64 p1, … ]`, one eight-byte
 * cell per payload. A payload wider than its cell lives in a heap cell of its
 * own, which the block owns, and the payload's cell holds that cell's address.
 */
std::string LlvmCodegen::emitSlotCtor(const IrExprStructCtor& expr) {
    std::vector<std::pair<std::string, IrType>> argVals;
    for (const IrExpr& a : expr.args) {
        std::string v = emitExpr(a);
        argVals.emplace_back(v, typeOf(a));
    }
    int64_t n = (int64_t)expr.fieldNames.size();  // 1 tag + payload count
    std::string raw = emitHeapAlloc(str((long long)(8LL * n)));
    registerSlotDrop(raw, expr);
    std::string tagSlot = nextTmp();
    emit("  " + tagSlot + " = bitcast i8* " + raw + " to i8**");
    emit("  store i8* " + at(argVals, 0).first + ", i8** " + tagSlot);
    for (int64_t i = 1; i < n; i++) {
        const auto& [v, t] = at(argVals, i);
        std::string boxed = payloadInCell(t) ? emitPayloadCell(v, t) : boxToI64(v, t);
        std::string p8 = nextTmp();
        emit("  " + p8 + " = getelementptr i8, i8* " + raw + ", i64 " + str((long long)(8LL * i)));
        std::string p = nextTmp();
        emit("  " + p + " = bitcast i8* " + p8 + " to i64*");
        emit("  store i64 " + boxed + ", i64* " + p);
    }
    return raw;
}

/**
 * Whether a payload of [type] is wider than the eight bytes of its cell in a
 * slot instance: an optional that carries a flag, a 16-byte integer, a Quad
 * or a vector. Each is held in a heap cell of its own, as an erased slot holds
 * a value of type parameter, so generic code reads the same layout.
 */
bool LlvmCodegen::payloadInCell(const IrType& type) {
    if (isFlagged(type)) return true;
    const IrTypeInteger* integer = irAs<IrTypeInteger>(type);
    return (integer && integer->bits > 64) || irIs<IrTypeQuad>(type) || irIs<IrTypeVector>(type);
}

/** The byte size of an LLVM value of [type], by the getelementptr-on-null idiom. */
std::string LlvmCodegen::emitSizeOf(const IrType& type) {
    std::string t = mapType(type);
    std::string end = nextTmp();
    emit("  " + end + " = getelementptr " + t + ", " + t + "* null, i32 1");
    std::string size = nextTmp();
    emit("  " + size + " = ptrtoint " + t + "* " + end + " to i64");
    return size;
}

/** [value], a payload too wide for its cell, stored in a new heap cell; the i64 is the cell's address. */
std::string LlvmCodegen::emitPayloadCell(const std::string& value, const IrType& type) {
    std::string t = mapType(type);
    std::string cell = emitHeapAlloc(emitSizeOf(type));
    std::string typed = nextTmp();
    emit("  " + typed + " = bitcast i8* " + cell + " to " + t + "*");
    emit("  store " + t + " " + value + ", " + t + "* " + typed + ", align 8");
    std::string address = nextTmp();
    emit("  " + address + " = ptrtoint i8* " + cell + " to i64");
    return address;
}

/** Has [raw], the block of [built], free the payloads it owns when it goes: all but those declared as a borrow. */
void LlvmCodegen::registerSlotDrop(const std::string& raw, const IrExprStructCtor& built) {
    const IrVariantShape* const* shape = variantShapes.get(built.name);
    std::vector<size_t> owned;
    for (size_t index = 0; index + 1 < built.args.size(); index++) {
        IrType payload = typeOf(built.args[index + 1]);
        const IrVariantPayload* declared = shape ? (*shape)->payload(built, index + 1) : nullptr;
        // A payload's own cell is freed as an allocation the payload owns is.
        if (payloadInCell(payload)) {
            owned.push_back(index);
            continue;
        }
        if (declared && declared->borrowed) continue;
        const IrTypeNullable* nullable = irAs<IrTypeNullable>(payload);
        IrType type = nullable ? nullable->inner : payload;
        const IrTypeNamed* named = irAs<IrTypeNamed>(type);
        if (irIs<IrTypeArray>(type) || irIs<IrTypeString>(type) || (irIs<IrTypeTuple>(type) && ownsTuples) ||
            (named && (structDefs.contains(named->name) || specDispatch.contains(named->name) || ownedSlots.contains(named->name)))) {
            owned.push_back(index);
        }
    }
    std::string key = "variant:";
    for (size_t i = 0; i < owned.size(); i++) {
        if (i > 0) key += ",";
        key += str((int)owned[i]);
    }
    std::string name;
    if (const std::string* existing = ownershipDrops.get(key)) {
        name = *existing;
    } else {
        std::string symbol = "__azora_drop_variant_" + str((int)ownershipDrops.size());
        std::string body = "define void @" + symbol + "(i8* %raw, i64 %unused) {\nentry:\n";
        for (size_t k = owned.size(); k-- > 0;) {
            size_t index = owned[k];
            std::string n = str((int)index);
            body += "  %slot.raw." + n + " = getelementptr i8, i8* %raw, i64 " + str((long long)(8LL * ((int64_t)index + 1))) + "\n";
            body += "  %slot." + n + " = bitcast i8* %slot.raw." + n + " to i8**\n";
            body += "  %value." + n + " = load i8*, i8** %slot." + n + "\n";
            body += "  store i8* null, i8** %slot." + n + "\n";
            body += "  call void @__azora_free(i8* %value." + n + ")\n";
        }
        body += "  ret void\n}\n";
        deferredFunctions.push_back(body);
        ownershipDrops.set(key, symbol);
        name = symbol;
    }
    emit("  call void @__azora_set_drop(i8* " + raw + ", void (i8*, i64)* @" + name + ", i64 1)");
}

/** Widens/reinterprets a payload value to the i64 slot cell it is stored in. */
std::string LlvmCodegen::boxToI64(const std::string& value, const IrType& type) {
    // Each temporary is taken as it is emitted: LLVM numbers them in order.
    if (IrTypes::isInteger(type) || irIs<IrTypeChar>(type)) return coerceNumeric(value, type, IrTypes::longType());
    if (irIs<IrTypeBool>(type)) {
        std::string t = nextTmp();
        emit("  " + t + " = zext i1 " + value + " to i64");
        return t;
    }
    if (irIs<IrTypeDouble>(type) || irIs<IrTypeQuad>(type)) {
        std::string t = nextTmp();
        emit("  " + t + " = bitcast double " + value + " to i64");
        return t;
    }
    if (irIs<IrTypeFloat>(type) || irIs<IrTypeHalf>(type)) {
        std::string width = irIs<IrTypeHalf>(type) ? "i16" : "i32";
        std::string b = nextTmp();
        emit("  " + b + " = bitcast " + mapType(type) + " " + value + " to " + width);
        std::string t = nextTmp();
        emit("  " + t + " = zext " + width + " " + b + " to i64");
        return t;
    }
    // Unit is an i8 zero.
    if (irIs<IrTypeUnit>(type)) {
        std::string t = nextTmp();
        emit("  " + t + " = zext i8 " + value + " to i64");
        return t;
    }
    // pointers (String, structs, slots)
    std::string t = nextTmp();
    emit("  " + t + " = ptrtoint " + mapType(type) + " " + value + " to i64");
    return t;
}

/** Reinterprets an i64 slot cell back to a payload value of [type]. */
std::string LlvmCodegen::unboxFromI64(const std::string& value, const IrType& type) {
    std::string t = nextTmp();
    if (IrTypes::isInteger(type) || irIs<IrTypeChar>(type)) return coerceNumeric(value, IrTypes::longType(), type);
    if (irIs<IrTypeBool>(type)) {
        emit("  " + t + " = trunc i64 " + value + " to i1");
        return t;
    }
    if (irIs<IrTypeDouble>(type) || irIs<IrTypeQuad>(type)) {
        emit("  " + t + " = bitcast i64 " + value + " to double");
        return t;
    }
    if (irIs<IrTypeFloat>(type) || irIs<IrTypeHalf>(type)) {
        std::string width = irIs<IrTypeHalf>(type) ? "i16" : "i32";
        std::string tr = nextTmp();
        emit("  " + tr + " = trunc i64 " + value + " to " + width);
        emit("  " + t + " = bitcast " + width + " " + tr + " to " + mapType(type));
        return t;
    }
    if (irIs<IrTypeUnit>(type)) {
        emit("  " + t + " = trunc i64 " + value + " to i8");
        return t;
    }
    emit("  " + t + " = inttoptr i64 " + value + " to " + mapType(type));
    return t;
}

/** Loads and unboxes payload [index] of a slot instance [slotPtr] (an i8*). */
std::string LlvmCodegen::emitSlotPayload(const std::string& slotPtr, int32_t index, const IrType& type) {
    std::string p8 = nextTmp();
    emit("  " + p8 + " = getelementptr i8, i8* " + slotPtr + ", i64 " + str((long long)(8LL * ((int64_t)index + 1))));
    if (payloadInCell(type)) {
        // The payload's cell holds the address of the payload's own cell.
        std::string p = nextTmp();
        emit("  " + p + " = bitcast i8* " + p8 + " to i8**");
        std::string cell = nextTmp();
        emit("  " + cell + " = load i8*, i8** " + p);
        std::string t = mapType(type);
        std::string typed = nextTmp();
        emit("  " + typed + " = bitcast i8* " + cell + " to " + t + "*");
        std::string value = nextTmp();
        emit("  " + value + " = load " + t + ", " + t + "* " + typed + ", align 8");
        return value;
    }
    std::string p = nextTmp();
    emit("  " + p + " = bitcast i8* " + p8 + " to i64*");
    std::string raw = nextTmp();
    emit("  " + raw + " = load i64, i64* " + p);
    return unboxFromI64(raw, type);
}

/** Loads payload [name] (`__0`, `__1`, …) of a slot instance [slotPtr] and leaves nothing in its cell: the drop finds it gone. */
std::string LlvmCodegen::emitPayloadTake(const std::string& slotPtr, const std::string& name, const IrType& type) {
    int32_t index = std::atoi(name.c_str() + 2);
    std::string t = mapType(type);
    // What is not an address owns nothing, and what has a cell of its own is freed with it.
    if (payloadInCell(type) || !endsWith(t, "*")) return emitSlotPayload(slotPtr, index, type);
    std::string cell = nextTmp();
    std::string typed = nextTmp();
    std::string value = nextTmp();
    emit("  " + cell + " = getelementptr i8, i8* " + slotPtr + ", i64 " + str((long long)(8LL * ((int64_t)index + 1))));
    emit("  " + typed + " = bitcast i8* " + cell + " to " + t + "*");
    emit("  " + value + " = load " + t + ", " + t + "* " + typed);
    emit("  store " + t + " null, " + t + "* " + typed);
    return value;
}

/** The member a union's storage is shaped after: its widest one. */
IrType LlvmCodegen::widestMember(const IrTopLevelStruct& def) {
    if (def.fields.empty()) return IrTypes::intType();
    const IrField* best = &def.fields[0];
    int32_t bestWidth = byteWidth(best->type);
    for (size_t i = 1; i < def.fields.size(); i++) {
        int32_t width = byteWidth(def.fields[i].type);
        if (width > bestWidth) {
            best = &def.fields[i];
            bestWidth = width;
        }
    }
    return best->type;
}

int32_t LlvmCodegen::byteWidth(const IrType& type) {
    if (irIs<IrTypeBool>(type) || isIntegerOf(type, 8, true) || isIntegerOf(type, 8, false)) return 1;
    if (isIntegerOf(type, 16, true) || isIntegerOf(type, 16, false)) return 2;
    if (isIntegerOf(type, 32, true) || isIntegerOf(type, 32, false) || irIs<IrTypeFloat>(type) || irIs<IrTypeChar>(type)) return 4;
    if (isIntegerOf(type, 64, true) || isIntegerOf(type, 64, false) || irIs<IrTypeISize>(type) || irIs<IrTypeUSize>(type) ||
        irIs<IrTypeDouble>(type)) {
        return 8;
    }
    if (isIntegerOf(type, 128, true) || isIntegerOf(type, 128, false) || irIs<IrTypeQuad>(type)) return 16;
    // Everything else is passed as a pointer.
    return 8;
}

/** A pointer to field [name] of struct value [target], or none if unknown. */
std::optional<LlvmCodegen::FieldPtr> LlvmCodegen::emitFieldPtr(const IrExpr& target, const std::string& name) {
    IrType targetType = typeOf(target);
    const IrTypeNamed* tt = irAs<IrTypeNamed>(targetType);
    if (!tt) return std::nullopt;
    const IrTopLevelStruct* const* found = structDefs.get(tt->name);
    if (!found) return std::nullopt;
    const IrTopLevelStruct& def = **found;
    int32_t fi = -1;
    for (size_t i = 0; i < def.fields.size(); i++) {
        if (def.fields[i].name == name) {
            fi = (int32_t)i;
            break;
        }
    }
    if (fi < 0) return std::nullopt;
    std::string st = "%struct." + sanitizeName(tt->name);
    std::string ptr = emitExpr(target);
    if (def.isUnion) {
        // Every member starts at offset 0; only the address's type differs.
        std::string slot = nextTmp();
        emit("  " + slot + " = getelementptr " + st + ", " + st + "* " + ptr + ", i32 0, i32 0");
        std::string ft = mapType(def.fields[(size_t)fi].type);
        std::string cast = nextTmp();
        emit("  " + cast + " = bitcast " + mapType(widestMember(def)) + "* " + slot + " to " + ft + "*");
        return FieldPtr{cast, def.fields[(size_t)fi].type, ft, "", false, false, def.fields[(size_t)fi].type};
    }
    std::string fp = nextTmp();
    emit("  " + fp + " = getelementptr " + st + ", " + st + "* " + ptr + ", i32 0, i32 " + str(fi));
    // The declared field type is what the slot holds; the concrete type comes
    // from the referring type's arguments.
    IrType concrete = concreteFieldType(def, fi, *tt);
    std::string held = mapType(def.fields[(size_t)fi].type);
    const IrField& field = def.fields[(size_t)fi];
    if (standsInPack(def, field)) return FieldPtr{fp, concrete, held, "", true, field.ownsValue, field.type};
    return FieldPtr{fp, concrete, held, dataTag(field.type), false, field.ownsValue, field.type, TextCleanup::isText(ownershipFieldType(def, fi, *tt))};
}

/** The type field [index] of [def] actually holds, given the arguments on the referring type. */
IrType LlvmCodegen::concreteFieldType(const IrTopLevelStruct& def, int32_t index, const IrTypeNamed& referring) {
    const IrType& declared = def.fields.at((size_t)index).type;
    if (referring.args.empty()) return declared;
    // Only a field declared *as* a parameter is substituted.
    int32_t position = (size_t)index < def.typeParamSlots.size() ? def.typeParamSlots[(size_t)index] : -1;
    if (position < 0 || position >= (int32_t)referring.args.size()) return declared;
    return referring.args[(size_t)position];
}

/** Converts [raw] for storage in a field whose slot is [slotLlvm]. */
std::string LlvmCodegen::coerceToField(const std::string& raw, const IrType& from, const IrType& fieldType, const IrType& slot) {
    std::string typed = coerceNumeric(raw, from, fieldType);
    if (mapType(fieldType) == mapType(slot)) return typed;
    return coerceNumeric(typed, fieldType, slot);
}

/** A native definition for one of `std.os` / `std.filesystem` / `std.time`'s bridges, or none. */
std::optional<std::string> LlvmCodegen::osIntrinsicBody(const IrTopLevelExtern& item) {
    // `std.time`'s host hooks read the system's clocks; a host that has its own takes their place.
    bool monotonic = item.name == "azoraTimeMonotonicNanoseconds";
    if (item.params.empty() && (monotonic || item.name == "azoraTimeUnixNanoseconds")) {
#ifdef __APPLE__
        bool darwin = targetTriple.empty() || contains(targetTriple, "-apple-");
#else
        bool darwin = contains(targetTriple, "-apple-");
#endif
        const char* steady = darwin ? "6" : "1";
        usesClock = true;
        return "define weak i64 @" + item.name + "() {\nentry:\n  %t = alloca { i64, i64 }\n  %r = call i32 @clock_gettime(i32 " +
               (monotonic ? steady : "0") +
               ", { i64, i64 }* %t)\n"
               "  %sp = getelementptr { i64, i64 }, { i64, i64 }* %t, i32 0, i32 0\n"
               "  %np = getelementptr { i64, i64 }, { i64, i64 }* %t, i32 0, i32 1\n"
               "  %s = load i64, i64* %sp\n"
               "  %n = load i64, i64* %np\n"
               "  %w = mul i64 %s, 1000000000\n"
               "  %v = add i64 %w, %n\n"
               "  ret i64 %v\n}\n\n";
    }
    if (item.foreign) return std::nullopt;
    std::string local = substringAfterLast(item.name, "_");
    const std::string& symbol = item.name;

    /** Names the address of a constant, one of the program's. */
    auto constant = [&](const std::string& reg, const std::string& value) {
        return reg + " = bitcast i8* " + addTextConstant(value) + " to i8*";
    };
    auto define = [](const std::string& signature, const std::vector<std::string>& lines) {
        std::string s = "define " + signature + " {\n";
        s += "entry:\n";
        for (const std::string& l : lines) s += "  " + l + "\n";
        s += "}\n";
        s += "\n";
        return s;
    };
    /** Reads a whole file into new text, or the constant "" when it cannot be opened. */
    auto readFileBody = [&](const std::string& name) {
        return define("i8* @" + name + "(i8* %a0)", {
                                                        constant("%m", "rb"),
                                                        "%f = call i8* @fopen(i8* %a0, i8* %m)",
                                                        "%bad = icmp eq i8* %f, null",
                                                        "br i1 %bad, label %none, label %open",
                                                        "none:",
                                                        "  ret i8* " + addTextConstant(""),
                                                        "open:",
                                                        "  %s1 = call i32 @fseek(i8* %f, i64 0, i32 2)",
                                                        "  %len = call i64 @ftell(i8* %f)",
                                                        "  %s2 = call i32 @fseek(i8* %f, i64 0, i32 0)",
                                                        "  %size = add i64 %len, 1",
                                                        "  %buf = call i8* @__azora_alloc(i64 %size)",
                                                        "  %got = call i64 @fread(i8* %buf, i64 1, i64 %len, i8* %f)",
                                                        "  %endp = getelementptr i8, i8* %buf, i64 %got",
                                                        "  store i8 0, i8* %endp",
                                                        "  %cl = call i32 @fclose(i8* %f)",
                                                        "  ret i8* %buf",
                                                    });
    };

    // Use the same FILE streams as print and println. The standard handles
    // are CRT functions on Windows and globals on POSIX.
    if ((symbolDenotes(symbol, "_ioReadByte") && item.params.empty()) ||
        (symbolDenotes(symbol, "_ioFlush") && item.params.size() == 1) ||
        ((symbolDenotes(symbol, "_ioWrite") || symbolDenotes(symbol, "_ioWriteByte")) && item.params.size() == 2)) {
        auto declare = [&](const std::string& declaration) { intrinsicDeclarations.add(runtimeDeclaration(declaration)); };
        std::vector<std::string> lines;
        auto stream = [&](int channel, std::string reg) {
            bool windows = contains(targetTriple, "windows");
#ifdef _WIN32
            if (targetTriple.empty()) windows = true;
#endif
            if (windows) {
                declare("declare i8* @__acrt_iob_func(i32)");
                lines.push_back(reg + " = call i8* @__acrt_iob_func(i32 " + str(channel) + ")");
                return;
            }
            std::string name = channel == 0 ? "stdin" : channel == 1 ? "stdout" : "stderr";
            bool darwin = contains(targetTriple, "-apple-");
#ifdef __APPLE__
            if (targetTriple.empty()) darwin = true;
#endif
            if (darwin) name = "__" + name + "p";
            intrinsicDeclarations.add("@" + name + " = external global i8*");
            lines.push_back(reg + " = load i8*, i8** @" + name);
        };
        if (local == "ioReadByte") {
            stream(0, "%input");
            declare("declare i32 @fgetc(i8*)");
            declare("declare i32 @ferror(i8*)");
            lines.push_back("%byte = call i32 @fgetc(i8* %input)");
            lines.push_back("%ended = icmp eq i32 %byte, -1");
            lines.push_back("br i1 %ended, label %end, label %data");
            lines.push_back("data: ret i32 %byte");
            lines.push_back("end:");
            lines.push_back("%err = call i32 @ferror(i8* %input)");
            lines.push_back("%ok = icmp eq i32 %err, 0");
            lines.push_back("%result = select i1 %ok, i32 -1, i32 -2");
            lines.push_back("ret i32 %result");
            return define("i32 @" + symbol + "()", lines);
        }
        lines.push_back("%stdout = icmp eq i32 %channel, 1");
        lines.push_back("%stderr = icmp eq i32 %channel, 2");
        lines.push_back("%valid = or i1 %stdout, %stderr");
        lines.push_back("br i1 %valid, label %send, label %invalid");
        lines.push_back("invalid: ret i1 false");
        lines.push_back("send:");
        stream(1, "%normal");
        stream(2, "%error");
        lines.push_back("%file = select i1 %stdout, i8* %normal, i8* %error");
        std::string signature = "zeroext i1 @" + symbol + "(i32 %channel";
        if (local == "ioFlush") {
            declare("declare i32 @fflush(i8*)");
            lines.push_back("%status = call i32 @fflush(i8* %file)");
            lines.push_back("%ok = icmp eq i32 %status, 0");
        } else if (local == "ioWriteByte") {
            signature += ", i32 %byte";
            declare("declare i32 @fputc(i32, i8*)");
            lines.push_back("%status = call i32 @fputc(i32 %byte, i8* %file)");
            lines.push_back("%ok = icmp ne i32 %status, -1");
        } else {
            signature += ", i8* %text";
            usesStrlen = true;
            declare("declare i64 @fwrite(i8*, i64, i64, i8*)");
            lines.push_back("%len = call i64 @strlen(i8* %text)");
            lines.push_back("%sent = call i64 @fwrite(i8* %text, i64 1, i64 %len, i8* %file)");
            lines.push_back("%ok = icmp eq i64 %sent, %len");
        }
        lines.push_back("ret i1 %ok");
        return define(signature + ")", lines);
    }

    // getenv, with "" for unset; the value is copied.
    if (local == "envVar" && item.params.size() == 1) {
        usesGetenv = true;
        usesStrCopy = true;
        return define("i8* @" + symbol + "(i8* %a0)", {
                                                          "%v = call i8* @getenv(i8* %a0)",
                                                          "%missing = icmp eq i8* %v, null",
                                                          constant("%e", ""),
                                                          "%r = select i1 %missing, i8* %e, i8* %v",
                                                          "%c = call i8* @__azora_str_copy(i8* %r)",
                                                          "ret i8* %c",
                                                      });
    }
    if (local == "hasEnvVar" && item.params.size() == 1) {
        usesGetenv = true;
        return define("i1 @" + symbol + "(i8* %a0)", {
                                                         "%v = call i8* @getenv(i8* %a0)",
                                                         "%r = icmp ne i8* %v, null",
                                                         "ret i1 %r",
                                                     });
    }
    if (local == "fsExists" && item.params.size() == 1) {
        usesAccess = true;
        return define("i1 @" + symbol + "(i8* %a0)", {
                                                         "%c = call i32 @access(i8* %a0, i32 0)",
                                                         "%r = icmp eq i32 %c, 0",
                                                         "ret i1 %r",
                                                     });
    }
    // Error name, newline, contents - the encoding `readText` reads.
    if (local == "fsRead" && item.params.size() == 1) {
        usesStdio = true;
        usesStrConcat = true;
        usesAllocatorRuntime = true;
        usesAccess = true;
        std::string head = define("i8* @" + symbol + "(i8* %a0)", {
                                                                      "%c = call i32 @access(i8* %a0, i32 0)",
                                                                      "%bad = icmp ne i32 %c, 0",
                                                                      "br i1 %bad, label %missing, label %present",
                                                                      "missing:",
                                                                      "  ret i8* " + addTextConstant("NotFound\n"),
                                                                      "present:",
                                                                      "  %body = call i8* @" + symbol + ".read(i8* %a0)",
                                                                      constant("  %nl", "\n"),
                                                                      "  %r = call i8* @__azora_str_concat(i8* %nl, i8* %body)",
                                                                      "  call void @__azora_free(i8* %body)",
                                                                      "  ret i8* %r",
                                                                  });
        return head + readFileBody(symbol + ".read");
    }
    if (local == "fsWrite" && item.params.size() == 3) {
        usesStdio = true;
        return define("i8* @" + symbol + "(i8* %a0, i8* %a1, i1 %a2)", {
                                                                           constant("%wm", "wb"),
                                                                           constant("%am", "ab"),
                                                                           "%mode = select i1 %a2, i8* %am, i8* %wm",
                                                                           "%f = call i8* @fopen(i8* %a0, i8* %mode)",
                                                                           "%bad = icmp eq i8* %f, null",
                                                                           "br i1 %bad, label %failed, label %write",
                                                                           "failed:",
                                                                           constant("  %wf", "WriteFailed"),
                                                                           "  ret i8* %wf",
                                                                           "write:",
                                                                           "  %p = call i32 @fputs(i8* %a1, i8* %f)",
                                                                           "  %cl = call i32 @fclose(i8* %f)",
                                                                           constant("  %e", ""),
                                                                           "  ret i8* %e",
                                                                       });
    }
    // Group the entire command, as the interpreter does. The newline
    // terminates even a trailing shell comment before the closing brace.
    if (local == "commandParts" && item.params.size() == 1) {
        usesStdio = true;
        usesSystem = true;
        usesStrConcat = true;
        usesIntToStr = true;
        usesGetpid = true;
        usesAllocatorRuntime = true;
        std::string head = define("i8* @" + symbol + "(i8* %a0)", {
                                                                      "%pid = call i32 @getpid()",
                                                                      "%pid64 = sext i32 %pid to i64",
                                                                      "%pidtxt = call i8* @__azora_int_to_str(i64 %pid64)",
                                                                      constant("%tmpbase", "/tmp/azora-command-"),
                                                                      "%tmp = call i8* @__azora_str_concat(i8* %tmpbase, i8* %pidtxt)",
                                                                      constant("%open", "{ "),
                                                                      "%group = call i8* @__azora_str_concat(i8* %open, i8* %a0)",
                                                                      constant("%redir", "\n} >"),
                                                                      "%c1 = call i8* @__azora_str_concat(i8* %group, i8* %redir)",
                                                                      "%c2 = call i8* @__azora_str_concat(i8* %c1, i8* %tmp)",
                                                                      constant("%err2out", " 2>&1"),
                                                                      "%cmd = call i8* @__azora_str_concat(i8* %c2, i8* %err2out)",
                                                                      "%status = call i32 @system(i8* %cmd)",
                                                                      "%shifted = ashr i32 %status, 8",
                                                                      "%code = and i32 %shifted, 255",
                                                                      "%code64 = sext i32 %code to i64",
                                                                      "%codetxt = call i8* @__azora_int_to_str(i64 %code64)",
                                                                      constant("%started", "\ntrue\n"),
                                                                      "%h1 = call i8* @__azora_str_concat(i8* %codetxt, i8* %started)",
                                                                      "%body = call i8* @" + symbol + ".read(i8* %tmp)",
                                                                      "%r = call i8* @__azora_str_concat(i8* %h1, i8* %body)",
                                                                      "call void @__azora_free(i8* %group)",
                                                                      "call void @__azora_free(i8* %pidtxt)",
                                                                      "call void @__azora_free(i8* %tmp)",
                                                                      "call void @__azora_free(i8* %c1)",
                                                                      "call void @__azora_free(i8* %c2)",
                                                                      "call void @__azora_free(i8* %cmd)",
                                                                      "call void @__azora_free(i8* %codetxt)",
                                                                      "call void @__azora_free(i8* %h1)",
                                                                      "call void @__azora_free(i8* %body)",
                                                                      "ret i8* %r",
                                                                  });
        return head + readFileBody(symbol + ".read");
    }
    return std::nullopt;
}

/** The libm function a `bridge func` stands for (its name, with an all-`Double` signature of the right arity), or none. */
std::optional<std::string> LlvmCodegen::mathIntrinsicOf(const IrTopLevelExtern& item) {
    // `powr` is Azora's real-exponent power; libm spells it `pow`.
    std::string name = unscopedName(item.name);
    if (name == "powr") name = "pow";
    int arity = libmArityOf(name);
    if (arity < 0) return std::nullopt;
    if ((int)item.params.size() != arity) return std::nullopt;
    if (!irIs<IrTypeDouble>(item.returnType)) return std::nullopt;
    for (const IrParam& p : item.params) {
        if (!irIs<IrTypeDouble>(p.second)) return std::nullopt;
    }
    return name;
}

/**
 * The correctly rounded routine a math `bridge func` calls in place of libm's,
 * which rounds differently on every platform (backend/rounded_math.h), or none.
 */
std::optional<RoundedMath::Function> LlvmCodegen::roundedMathOf(const IrTopLevelExtern& item) {
    std::optional<std::string> libm = mathIntrinsicOf(item);
    return libm ? RoundedMath::named(*libm) : std::nullopt;
}

}  // namespace azora
