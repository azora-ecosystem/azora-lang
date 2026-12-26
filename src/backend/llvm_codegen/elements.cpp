// LlvmCodegen: how an array holds its elements.
//
// A pack that owns nothing - numbers, enums - stands in the array itself, side
// by side with the others, rather than in a block of its own that a slot points
// to. The array's header says how far apart: bits 48-63 of its second word are
// the bytes of one element, or 0 in an array of slots, each eight bytes wide and
// holding a number, or the address of a block. The width is written where the
// array is made and never changes.
//
// An element read out of such an array is its address inside the array: the
// pack's fields are read and written there. Whoever keeps an element for
// longer gets a copy in a block of its own, and storing one copies its
// contents in and frees the block it came in.
//
// Such a pack stands in the packs that have it as a field in the same way, and
// is read, written and given away as an element is.
//
// Code that names the element's type knows its width, but generic code nobody
// described the type to makes arrays of slots, and those reach it too: it asks
// the header. Erased code knows neither, and takes the width from there.
#include "backend/llvm_codegen.h"

#include "base/collections.h"
#include "base/failure.h"
#include "base/text.h"

#include <algorithm>

namespace azora {

namespace {

/** The widest pack an array holds in place; a wider one is moved less by its address. */
constexpr int32_t WIDEST_IN_PLACE = 128;

int32_t roundUp(int32_t size, int32_t to) { return (size + to - 1) / to * to; }

}  // namespace

/** The bytes a pack's field [field] takes and is aligned to, as LLVM lays it out; none for one no array holds in place. */
std::optional<std::pair<int32_t, int32_t>> LlvmCodegen::plainFieldLayout(const IrField& field) {
    const IrTypeNullable* optional = irAs<IrTypeNullable>(field.type);
    const IrType& held = optional ? optional->inner : field.type;
    switch (held.kind()) {
    case IrTypeKind::Integer:
    case IrTypeKind::Half:
    case IrTypeKind::Float:
    case IrTypeKind::Double:
    case IrTypeKind::Bool:
    case IrTypeKind::Char:
    case IrTypeKind::ISize:
    case IrTypeKind::USize:
        break;
    case IrTypeKind::Named: {
        if (!field.ownsValue) return std::nullopt;
        // A named type without a layout of its own is an enum: the address of its case's name.
        if (!structDefs.contains(irCast<IrTypeNamed>(held).name)) break;
        std::pair<int32_t, int32_t> layout = inlineLayout(field.type);
        if (layout.first == 0) return std::nullopt;
        return layout;
    }
    default:
        return std::nullopt;
    }
    int32_t size = sizeOfScalar(field.type);
    // An element starts eight bytes past a multiple of sixteen.
    if (IrTypes::crossesInCell(held)) return std::nullopt;
    if (isFlagged(field.type)) return std::make_pair(16, 8);
    if (const IrTypeInteger* integer = irAs<IrTypeInteger>(field.type)) {
        size = 1;
        while (size * 8 < integer->bits) size *= 2;
    }
    return std::make_pair(size, size);
}

/**
 * The bytes a value of [type] takes where an array or another pack holds it in
 * place, and what it is aligned to there; no bytes where they hold its address.
 */
std::pair<int32_t, int32_t> LlvmCodegen::inlineLayout(const IrType& type) {
    const IrTypeNamed* named = irAs<IrTypeNamed>(type);
    if (!named || !named->args.empty()) return {0, 1};
    if (auto known = inlineLayouts.find(named->name); known != inlineLayouts.end()) return known->second;
    // A pack that holds one of its own type, somewhere inside, is not plain.
    inlineLayouts[named->name] = {0, 1};
    // A view points back to its pack, which must keep its address when an array grows.
    if (specTypeIds.contains(named->name) || !ownsNothing(type)) return {0, 1};
    const IrTopLevelStruct& def = **structDefs.get(named->name);
    int32_t end = 0;
    int32_t alignment = 1;
    bool plain = !def.isUnion && !def.fields.empty();
    for (const IrField& field : def.fields) {
        std::optional<std::pair<int32_t, int32_t>> layout = plain ? plainFieldLayout(field) : std::nullopt;
        if (!layout) {
            plain = false;
            break;
        }
        end = roundUp(end, layout->second) + layout->first;
        alignment = std::max(alignment, layout->second);
    }
    int32_t bytes = plain ? roundUp(end, alignment) : 0;
    if (bytes > WIDEST_IN_PLACE) bytes = 0;
    return inlineLayouts[named->name] = {bytes, alignment};
}

/** Whether a pack [def] holds its [field] itself, among its other fields, rather than the address of a block. */
bool LlvmCodegen::standsInPack(const IrTopLevelStruct& def, const IrField& field) { return !def.isUnion && field.ownsValue && inlineBytes(field.type) > 0; }

/** Whether [value] reads a field that stands in its pack: a part of that pack's block, never one of its own. */
bool LlvmCodegen::isPlacedField(const IrExpr& value) {
    const IrExprMember* member = as<IrExprMember>(value);
    const IrTypeNamed* owner = member ? irAs<IrTypeNamed>(typeOf(member->target)) : nullptr;
    const IrTopLevelStruct* const* def = owner ? structDefs.get(owner->name) : nullptr;
    if (!def) return false;
    return std::any_of((*def)->fields.begin(), (*def)->fields.end(), [&](const IrField& f) { return f.name == member->name && standsInPack(**def, f); });
}

/**
 * What LLVM is told of an access to an array's length or the width of its
 * elements: no value written to a field or an element changes them. So a loop
 * over an array asks how long it is, and where it is, once.
 */
std::string LlvmCodegen::shapeTag() {
    usesTags = true;
    return ", !tbaa !5";
}

/**
 * What LLVM is told of an access to a field or an element of [type]: where a
 * number with a fraction is there is no whole one, and where either is there is
 * no address. So a loop that writes numbers finds its arrays once. Any other
 * value, and one handled by code compiled once for every type, may be in the
 * place of each of these. A block given back and taken again may hold another
 * kind of value; that is safe, as nothing moves past the calls that do so.
 */
std::string LlvmCodegen::dataTag(const IrType& type) {
    usesTags = true;
    if (irIs<IrTypeDouble>(type) || irIs<IrTypeFloat>(type) || irIs<IrTypeHalf>(type)) return ", !tbaa !7";
    if (irIs<IrTypeInteger>(type) || irIs<IrTypeBool>(type) || irIs<IrTypeChar>(type)) return ", !tbaa !10";
    const IrTypeNullable* optional = irAs<IrTypeNullable>(type);
    bool address = endsWith(mapType(type), "*") && !erasedElement(optional ? optional->inner : type);
    return address ? ", !tbaa !8" : ", !tbaa !6";
}

/** The tree the tags above name: shape and data under one root; a fraction, an address and a whole number under data. */
void LlvmCodegen::buildTags(std::string& sb) {
    sb += trimIndent(R"LL(
; what accesses may meet
!0 = !{!"azora"}
!1 = !{!"shape", !0, i64 0}
!2 = !{!"data", !0, i64 0}
!3 = !{!"fraction", !2, i64 0}
!4 = !{!"address", !2, i64 0}
!5 = !{!1, !1, i64 0}
!6 = !{!2, !2, i64 0}
!7 = !{!3, !3, i64 0}
!8 = !{!4, !4, i64 0}
!9 = !{!"whole", !2, i64 0}
!10 = !{!9, !9, i64 0}
; how many elements an array may have
!11 = !{i64 0, i64 2147483648}
)LL");
}

/** Whether code here does not know what [element] is, so that only the array can tell how it holds one. */
bool LlvmCodegen::erasedElement(const IrType& element) {
    if (irIs<IrTypeAny>(element)) return true;
    const IrTypeNamed* named = irAs<IrTypeNamed>(element);
    return named && named->args.empty() && mapType(element) == "i8*" && !specDispatch.contains(named->name) && !ownedSlots.contains(named->name) &&
           !enumNames.contains(named->name);
}

/**
 * What `__witness_elements` answers for a type an array holds in erased code:
 * the bytes of one held in place, -1 where each slot holds an allocation of
 * the array's own, 0 where it holds the value itself.
 */
int32_t LlvmCodegen::elementBytes(const IrType& type) {
    if (int32_t bytes = inlineBytes(type)) return bytes;
    const IrTypeNullable* nullable = irAs<IrTypeNullable>(type);
    return heldInCell(type, IrTypes::any()) || isOwnedBlock(nullable ? nullable->inner : type) ? -1 : 0;
}

/** Asks the array at [raw] how it holds its elements, of type [element]. Nothing is asked where only slots can hold them. */
LlvmCodegen::ElementLayout LlvmCodegen::elementLayout(const std::string& raw, const IrType& element) {
    int32_t bytes = inlineBytes(element);
    if (bytes == 0 && !erasedElement(element)) return {};
    std::string at = nextTmp();
    std::string slot = nextTmp();
    ElementLayout layout;
    layout.width = nextTmp();
    layout.inPlace = nextTmp();
    emit("  " + at + " = getelementptr i8, i8* " + raw + ", i64 -2");
    emit("  " + slot + " = bitcast i8* " + at + " to i16*");
    emit("  " + layout.width + " = load i16, i16* " + slot + shapeTag());
    emit("  " + layout.inPlace + " = icmp ne i16 " + layout.width + ", 0");
    layout.bytes = str(bytes);
    if (bytes == 0) {
        layout.bytes = nextTmp();
        emit("  " + layout.bytes + " = zext i16 " + layout.width + " to i64");
    }
    return layout;
}

/** An array of [bytes]-wide elements, all in place, is what the new block at [raw] will hold. */
void LlvmCodegen::emitElementWidth(const std::string& raw, const std::string& bytes) {
    std::string at = nextTmp();
    std::string slot = nextTmp();
    emit("  " + at + " = getelementptr i8, i8* " + raw + ", i64 -2");
    emit("  " + slot + " = bitcast i8* " + at + " to i16*");
    emit("  store i16 " + bytes + ", i16* " + slot);
}

/** The address of element [index] of the array at [raw], [bytes] apart from the next. */
std::string LlvmCodegen::elementAddress(const std::string& raw, const std::string& index, const std::string& bytes) {
    std::string data = nextTmp();
    std::string offset = nextTmp();
    std::string address = nextTmp();
    emit("  " + data + " = getelementptr i8, i8* " + raw + ", i64 8");
    emit("  " + offset + " = mul i64 " + index + ", " + bytes);
    emit("  " + address + " = getelementptr i8, i8* " + data + ", i64 " + offset);
    return address;
}

/** The address of slot [index] of the array at [raw], whose slots hold a [type]. */
std::string LlvmCodegen::slotAddress(const std::string& raw, const std::string& index, const std::string& type) {
    std::string dataRaw = nextTmp();
    emit("  " + dataRaw + " = getelementptr i8, i8* " + raw + ", i64 8");
    std::string data = nextTmp();
    emit("  " + data + " = bitcast i8* " + dataRaw + " to " + type + "*");
    std::string slot = nextTmp();
    emit("  " + slot + " = getelementptr " + type + ", " + type + "* " + data + ", i64 " + index);
    return slot;
}

/** [address], an `i8*`, as a value of [type]. */
std::string LlvmCodegen::typedAddress(const std::string& address, const std::string& type) {
    if (type == "i8*") return address;
    std::string typed = nextTmp();
    emit("  " + typed + " = bitcast i8* " + address + " to " + type);
    return typed;
}

/** Runs [inPlace] where the array of [layout] holds its elements in place and [apart] where it has slots, and answers what each did. */
std::string LlvmCodegen::perLayout(const ElementLayout& layout, const std::string& type, const std::function<std::string()>& inPlace,
                                   const std::function<std::string()>& apart) {
    std::string here = nextLabel("elements_here");
    std::string slots = nextLabel("elements_apart");
    std::string done = nextLabel("elements_done");
    emitTerminator("  br i1 " + layout.inPlace + ", label %" + here + ", label %" + slots);
    startBlock(here);
    std::string first = inPlace();
    std::string firstEnd = currentBlock;
    emitTerminator("  br label %" + done);
    startBlock(slots);
    std::string second = apart();
    std::string secondEnd = currentBlock;
    emitTerminator("  br label %" + done);
    startBlock(done);
    if (type.empty()) return "";
    std::string result = nextTmp();
    emit("  " + result + " = phi " + type + " [ " + first + ", %" + firstEnd + " ], [ " + second + ", %" + secondEnd + " ]");
    return result;
}

/** Element [index] of the array at [raw]: what its slot holds, or its address where it stands in the array itself. */
std::string LlvmCodegen::emitElement(const std::string& raw, const std::string& index, const IrType& element, const ElementLayout& layout) {
    std::string type = mapType(element);
    auto held = [&] {
        std::string slot = slotAddress(raw, index, type);
        std::string value = nextTmp();
        emit("  " + value + " = load " + type + ", " + type + "* " + slot + ", align 1" + dataTag(element));
        return value;
    };
    if (!layout.asked()) return held();
    return perLayout(layout, type, [&] { return typedAddress(elementAddress(raw, index, layout.bytes), type); }, held);
}

/** Whether [value] is read where it is held: what it names stays the holder's. */
bool LlvmCodegen::readInPlace(const IrExpr& value) {
    if (const IrExprNumCast* cast = as<IrExprNumCast>(value)) return readInPlace(cast->value);
    const IrExprCall* call = as<IrExprCall>(value);
    return is<IrExprIndex>(value) || is<IrExprMember>(value) || is<IrExprTupleAccess>(value) || (call && call->name == "__deref");
}

/** Whether evaluating [value] may run code of the program's, which can grow, shrink or replace any array it reaches. */
bool LlvmCodegen::runsCode(const IrExpr& value) {
    auto any = [this](const std::vector<IrExpr>& parts) { return std::any_of(parts.begin(), parts.end(), [this](const IrExpr& e) { return runsCode(e); }); };
    switch (value.kind()) {
    case IrExprKind::IntLiteral:
    case IrExprKind::DoubleLiteral:
    case IrExprKind::BoolLiteral:
    case IrExprKind::StringLiteral:
    case IrExprKind::CharLiteral:
    case IrExprKind::Var:
        return false;
    case IrExprKind::Member: return runsCode(cast<IrExprMember>(value).target);
    case IrExprKind::Index: return runsCode(cast<IrExprIndex>(value).target) || runsCode(cast<IrExprIndex>(value).index);
    case IrExprKind::Unary: return runsCode(cast<IrExprUnary>(value).operand);
    case IrExprKind::Binary: return runsCode(cast<IrExprBinary>(value).left) || runsCode(cast<IrExprBinary>(value).right);
    case IrExprKind::NumCast: return runsCode(cast<IrExprNumCast>(value).value);
    case IrExprKind::StructCtor: return any(cast<IrExprStructCtor>(value).args);
    case IrExprKind::Call: {
        const IrExprCall& call = cast<IrExprCall>(value);
        // What the backends make themselves, and what other languages do, changes no array of the program's.
        bool own = call.receiver || (funcReturnTypes.count(call.name) && !nativeExterns.count(call.name));
        return own || any(call.args);
    }
    default: return true;
    }
}

/** Whether the way to [place] goes through an element of an array, which stands elsewhere once the array has moved. */
bool LlvmCodegen::throughElement(const IrExpr& place) {
    if (const IrExprMember* m = as<IrExprMember>(place)) return throughElement(m->target);
    if (const IrExprNumCast* c = as<IrExprNumCast>(place)) return throughElement(c->value);
    const IrExprIndex* i = as<IrExprIndex>(place);
    return i && (irIs<IrTypeArray>(typeOf(i->target)) || throughElement(i->target));
}

/** [place], each index on the way to it computed once, now: it can be looked up again after other code ran. */
IrExpr LlvmCodegen::steadyPlace(const IrExpr& place) {
    if (const IrExprMember* m = as<IrExprMember>(place)) {
        IrExprMember c = *m;
        c.target = steadyPlace(m->target);
        return make(arena, std::move(c));
    }
    if (const IrExprNumCast* n = as<IrExprNumCast>(place)) {
        IrExprNumCast c = *n;
        c.value = steadyPlace(n->value);
        return make(arena, std::move(c));
    }
    const IrExprIndex* i = as<IrExprIndex>(place);
    if (!i) return place;
    IrExprIndex c = *i;
    c.target = steadyPlace(i->target);
    if (!is<IrExprIntLiteral>(i->index)) {
        IrType type = typeOf(i->index);
        std::string value = emitExpr(i->index);
        std::string slot = emitEntrySlot(mapType(type));
        std::string name = "__index" + slot;
        emit("  store " + mapType(type) + " " + value + ", " + mapType(type) + "* " + slot);
        localVars[name] = LocalVar{slot, mapType(type)};
        c.index = make(arena, IrExprVar{name, type});
    }
    return make(arena, std::move(c));
}

/** The fields of a plain pack [expr] builds, as one LLVM value: it is given no block. */
std::string LlvmCodegen::emitPackContents(const IrExprStructCtor& expr) {
    const IrTopLevelStruct& def = **structDefs.get(expr.name);
    auto fieldAt = [&](size_t i) {
        return std::find_if(def.fields.begin(), def.fields.end(), [&](const IrField& f) { return i < expr.fieldNames.size() && f.name == expr.fieldNames[i]; });
    };
    std::vector<std::pair<std::string, IrType>> values;
    for (size_t i = 0; i < expr.args.size(); i++) {
        if (auto field = fieldAt(i); field != def.fields.end() && standsInPack(def, *field)) {
            KeptElement kept = emitKept(expr.args[i], field->type);
            releaseKept(kept, field->type);
            values.emplace_back(kept.contents, field->type);
            continue;
        }
        std::string value = emitExpr(expr.args[i]);
        values.emplace_back(value, typeOf(expr.args[i]));
    }
    std::string pack = "%struct." + sanitizeName(expr.name);
    std::string contents = "zeroinitializer";
    for (size_t i = 0; i < values.size(); i++) {
        auto field = fieldAt(i);
        if (field == def.fields.end()) continue;
        bool placed = standsInPack(def, *field);
        std::string type = placed ? removeSuffix(mapType(field->type), "*") : mapType(field->type);
        std::string value = placed ? values[i].first : coerceToField(values[i].first, values[i].second, field->type, field->type);
        std::string next = nextTmp();
        emit("  " + next + " = insertvalue " + pack + " " + contents + ", " + type + " " + value + ", " + str((int)(field - def.fields.begin())));
        contents = next;
    }
    return contents;
}

/**
 * [value] as an array of [element] keeps it. A plain pack is taken by its
 * contents, so one built or copied only to be kept gets no block of its own.
 */
LlvmCodegen::KeptElement LlvmCodegen::emitKept(const IrExpr& value, const IrType& element) {
    KeptElement kept;
    std::string type = mapType(element);
    if (inlineBytes(element) == 0) {
        std::string raw = emitExpr(value);
        kept.value = coerceNumeric(raw, typeOf(value), element);
        kept.owned = !readInPlace(value);
        return kept;
    }
    std::string pack = type.substr(0, type.size() - 1);
    const std::string& name = irCast<IrTypeNamed>(element).name;
    if (const IrExprStructCtor* built = as<IrExprStructCtor>(value); built && built->name == name) {
        kept.contents = emitPackContents(*built);
        return kept;
    }
    // A field nobody gave a value yet.
    if (const IrExprVar* none = as<IrExprVar>(value); none && none->name == "__null") {
        kept.contents = "zeroinitializer";
        return kept;
    }
    const IrExpr* read = &value;
    if (const IrExprCall* call = as<IrExprCall>(value); call && call->args.size() == 1 && mapType(typeOf(call->args[0])) == type) {
        const IrExprIndex* index = as<IrExprIndex>(call->args[0]);
        bool moved = call->name == "__take" && (isPlacedField(call->args[0]) || (index && irIs<IrTypeArray>(typeOf(index->target))));
        if (moved || call->name == "__isolated") read = &call->args[0];
    }
    std::string raw = emitExpr(*read);
    std::string held = coerceNumeric(raw, typeOf(*read), element);
    kept.contents = nextTmp();
    emit("  " + kept.contents + " = load " + pack + ", " + type + " " + held);
    if (read == &value) {
        kept.value = held;
        kept.owned = !readInPlace(value);
    }
    return kept;
}

/** Copies [kept] to [address], where a value of [element], [bytes] wide, stands, and frees the block it came in. */
void LlvmCodegen::emitContents(const std::string& address, const IrType& element, const std::string& bytes, const KeptElement& kept) {
    std::string type = mapType(element);
    if (!kept.contents.empty()) {
        std::string typed = typedAddress(address, type);
        emit("  store " + type.substr(0, type.size() - 1) + " " + kept.contents + ", " + type + " " + typed);
    } else {
        usesMemcpy = true;
        std::string copied = nextTmp();
        emit("  " + copied + " = call i8* @memcpy(i8* " + address + ", i8* " + kept.value + ", i64 " + bytes + ")");
    }
    releaseKept(kept, element);
}

/** Has [field], which stands in its pack, be [kept], and frees the block it came in. */
void LlvmCodegen::emitFieldContents(const FieldPtr& field, const KeptElement& kept) {
    emit("  store " + removeSuffix(field.llvm, "*") + " " + kept.contents + ", " + field.llvm + " " + field.address);
    releaseKept(kept, field.type);
}

/** Frees the block [kept] came in, where it goes with its contents. */
void LlvmCodegen::releaseKept(const KeptElement& kept, const IrType& element) {
    if (!kept.owned) return;
    std::string type = mapType(element);
    std::string block = kept.value;
    if (type != "i8*") {
        block = nextTmp();
        emit("  " + block + " = bitcast " + type + " " + kept.value + " to i8*");
    }
    usesAllocatorRuntime = true;
    emit("  call void @" + std::string(ownsNothing(element) ? "__azora_release" : "__azora_free") + "(i8* " + block + ")");
}

/** A copy of the [bytes] at [address], in a block of its own, as a [type]. */
std::string LlvmCodegen::emitBoxed(const std::string& address, const std::string& bytes, const std::string& type) {
    usesElements = true;
    std::string box = nextTmp();
    emit("  " + box + " = call i8* @__azora_element_box(i8* " + address + ", i64 " + bytes + ")");
    return typedAddress(box, type);
}

/** Has element [index] of the array at [raw] be [kept], in place of the one it [replaces], if it does. */
void LlvmCodegen::emitStoreElement(const std::string& raw, const std::string& index, const IrType& element, const ElementLayout& layout,
                                   const KeptElement& kept, bool replaces) {
    std::string type = mapType(element);
    auto apart = [&]() -> std::string {
        std::string value = kept.value;
        if (value.empty()) {
            // Nobody made a block for it yet.
            std::string box = emitHeapAlloc(str(inlineBytes(element)));
            value = typedAddress(box, type);
            emit("  store " + type.substr(0, type.size() - 1) + " " + kept.contents + ", " + type + " " + value);
        }
        std::string slot = slotAddress(raw, index, type);
        if (replaces) {
            std::string old = nextTmp();
            emit("  " + old + " = load " + type + ", " + type + "* " + slot + ", align 1" + dataTag(element));
            emitArrayElementDrop(raw, old, element, value);
        }
        emit("  store " + type + " " + value + ", " + type + "* " + slot + ", align 1" + dataTag(element));
        return "";
    };
    if (!layout.asked()) {
        apart();
        return;
    }
    perLayout(layout, "", [&]() -> std::string {
        emitContents(elementAddress(raw, index, layout.bytes), element, layout.bytes, kept);
        return "";
    }, apart);
}

/** Element [index] of the array at [raw] in a block of its own: what its slot held, leaving it empty, or a copy of what stands there. */
std::string LlvmCodegen::emitTakenElement(const std::string& raw, const std::string& index, const IrType& element, const ElementLayout& layout) {
    std::string type = mapType(element);
    return perLayout(layout, type, [&] { return emitBoxed(elementAddress(raw, index, layout.bytes), layout.bytes, type); }, [&] {
        std::string slot = slotAddress(raw, index, type);
        std::string held = nextTmp();
        emit("  " + held + " = load " + type + ", " + type + "* " + slot + ", align 1");
        emit("  store " + type + " null, " + type + "* " + slot + ", align 1");
        return held;
    });
}

/** The element of an array that [statement], `take xs[i]`, takes out for nobody, if it is one. */
const IrExprIndex* LlvmCodegen::discardedElement(const IrExpr& statement) {
    const IrExprCall* call = as<IrExprCall>(statement);
    const IrExprIndex* place = call && call->name == "__take" && call->args.size() == 1 ? as<IrExprIndex>(call->args[0]) : nullptr;
    if (!place || !irIs<IrTypeArray>(typeOf(place->target))) return nullptr;
    return endsWith(mapType(irCast<IrTypeArray>(typeOf(place->target)).element), "*") ? place : nullptr;
}

/** Whether [statement] is `take self.size` of a field that stands in its pack: nothing is left of it to destroy. */
bool LlvmCodegen::discardsPlacedField(const IrExpr& statement) {
    const IrExprCall* call = as<IrExprCall>(statement);
    return call && call->name == "__take" && call->args.size() == 1 && isPlacedField(call->args[0]);
}

/** Destroys the element at [place] and leaves its slot empty; one that stands in the array owns nothing, and is only counted as gone. */
void LlvmCodegen::emitDiscardedElement(const IrExprIndex& place) {
    const IrType& element = irCast<IrTypeArray>(typeOf(place.target)).element;
    std::string raw = emitExpr(place.target);
    std::string indexValue = emitExpr(place.index);
    std::string index = indexToI64(indexValue, typeOf(place.index));
    emitBoundsCheck(raw, index);
    std::string type = mapType(element);
    auto apart = [&]() -> std::string {
        std::string slot = slotAddress(raw, index, type);
        std::string held = nextTmp();
        emit("  " + held + " = load " + type + ", " + type + "* " + slot + ", align 1" + dataTag(element));
        emit("  store " + type + " null, " + type + "* " + slot + ", align 1" + dataTag(element));
        emitArrayElementDrop(raw, held, element, "null");
        return "";
    };
    if (ElementLayout layout = elementLayout(raw, element); layout.asked()) {
        perLayout(layout, "", [] { return std::string(); }, apart);
    } else {
        apart();
    }
}

/**
 * `__lift(copy[i])`: what the slot of an array just copied holds, which is the
 * first array's, leaving it empty for a copy to be stored; or the address of
 * the element, where it stands in the new array already.
 */
std::string LlvmCodegen::emitLiftedElement(const IrExprIndex& place) {
    const IrType& element = irCast<IrTypeArray>(typeOf(place.target)).element;
    std::string raw = emitExpr(place.target);
    std::string indexValue = emitExpr(place.index);
    std::string index = indexToI64(indexValue, typeOf(place.index));
    std::string type = mapType(element);
    auto held = [&] {
        std::string slot = slotAddress(raw, index, type);
        std::string value = nextTmp();
        emit("  " + value + " = load " + type + ", " + type + "* " + slot + ", align 1");
        emit("  store " + type + " null, " + type + "* " + slot + ", align 1");
        return value;
    };
    ElementLayout layout = elementLayout(raw, element);
    return layout.asked() ? perLayout(layout, type, [&] { return typedAddress(elementAddress(raw, index, layout.bytes), type); }, held) : held();
}

/** The array at [raw], of [layout], with room for one element more; it may have moved. */
std::string LlvmCodegen::emitGrownArray(const std::string& raw, const IrType& element, const ElementLayout& layout) {
    usesArrayGrow = true;
    std::string stride = nextTmp();
    emit("  " + stride + " = select i1 " + layout.inPlace + ", i64 " + layout.bytes + ", i64 8");
    std::string grown = nextTmp();
    emit("  " + grown + " = call i8* @__azora_array_grow(i8* " + raw + ", i64 " + stride + ")");
    // A block that moved carries only its size over.
    emitElementWidth(grown, layout.width);
    registerArrayDrop(grown, element);
    return grown;
}

/** The value of `array.remove(index)` or, where it is handed over, `removeAt(index)`, for elements that may stand in the array. */
std::string LlvmCodegen::emitRemovedElement(const std::string& raw, const std::string& index, const IrType& element, bool transfer) {
    usesElements = true;
    std::string removed = nextTmp();
    emit("  " + removed + " = call i8* @__azora_element_remove(i8* " + raw + ", i64 " + index + ", i1 " + (transfer ? "true" : "false") + ")");
    return transfer ? typedAddress(removed, mapType(element)) : "void";
}

/** `[a, b, ...cs]` of a pack held in place. Each part is evaluated after what came before it was copied. */
std::string LlvmCodegen::emitPlainSpreadLiteral(const IrExprArrayLiteral& expr, const IrType& element) {
    std::string bytes = str(inlineBytes(element));
    std::string raw = emitHeapAlloc("8");
    std::string lengthSlot = nextTmp();
    emit("  " + lengthSlot + " = bitcast i8* " + raw + " to i64*");
    emit("  store i64 0, i64* " + lengthSlot);
    emitElementWidth(raw, bytes);
    usesMemcpy = true;
    for (const IrExpr& part : expr.elements) {
        const IrExprSpread* spread = as<IrExprSpread>(part);
        KeptElement kept;
        std::string source;
        std::string count = "1";
        if (spread) {
            source = emitExpr(spread->array);
            count = emitArrayLengthI64(source);
        } else {
            kept = emitKept(part, element);
        }
        std::string length = emitArrayLengthI64(raw);
        std::string longer = nextTmp();
        std::string held = nextTmp();
        std::string size = nextTmp();
        emit("  " + longer + " = add i64 " + length + ", " + count);
        emit("  " + held + " = mul i64 " + longer + ", " + bytes);
        emit("  " + size + " = add i64 " + held + ", 8");
        std::string grown = emitHeapAlloc(size);
        emitElementWidth(grown, bytes);
        std::string before = nextTmp();
        std::string filled = nextTmp();
        std::string copied = nextTmp();
        emit("  " + before + " = mul i64 " + length + ", " + bytes);
        emit("  " + filled + " = add i64 " + before + ", 8");
        emit("  " + copied + " = call i8* @memcpy(i8* " + grown + ", i8* " + raw + ", i64 " + filled + ")");
        std::string longerSlot = nextTmp();
        emit("  " + longerSlot + " = bitcast i8* " + grown + " to i64*");
        emit("  store i64 " + longer + ", i64* " + longerSlot);
        // Only the builder's old buffer is freed; a source stays its owner's.
        emit("  call void @__azora_free(i8* " + raw + ")");
        raw = grown;
        ElementLayout layout{"true", bytes, bytes};
        if (!spread) {
            emitStoreElement(raw, length, element, layout, kept, false);
            continue;
        }
        ElementLayout from = elementLayout(source, element);
        emitCountedLoop("spread", count, [&](const std::string& index) {
            std::string type = mapType(element);
            KeptElement one;
            std::string value = emitElement(source, index, element, from);
            one.contents = nextTmp();
            emit("  " + one.contents + " = load " + type.substr(0, type.size() - 1) + ", " + type + " " + value);
            std::string at = nextTmp();
            emit("  " + at + " = add i64 " + length + ", " + index);
            emitStoreElement(raw, at, element, layout, one, false);
        });
    }
    return raw;
}

/** Runs [body] for each index below [count], an i64. */
void LlvmCodegen::emitCountedLoop(const std::string& name, const std::string& count, const std::function<void(const std::string&)>& body) {
    std::string slot = emitEntrySlot("i64");
    std::string condition = nextLabel(name + "_cond");
    std::string each = nextLabel(name + "_body");
    std::string end = nextLabel(name + "_end");
    emit("  store i64 0, i64* " + slot);
    emitTerminator("  br label %" + condition);
    startBlock(condition);
    std::string index = nextTmp();
    std::string more = nextTmp();
    emit("  " + index + " = load i64, i64* " + slot);
    emit("  " + more + " = icmp ult i64 " + index + ", " + count);
    emitTerminator("  br i1 " + more + ", label %" + each + ", label %" + end);
    startBlock(each);
    body(index);
    std::string next = nextTmp();
    emit("  " + next + " = add i64 " + index + ", 1");
    emit("  store i64 " + next + ", i64* " + slot);
    emitTerminator("  br label %" + condition);
    startBlock(end);
}

/** The functions the code above calls. */
void LlvmCodegen::buildElementRuntime(std::string& sb) {
    if (!usesElements) return;
    usesMemcpy = true;
    sb += "; runtime: elements that stand in their array\n";
    sb += runtimeDeclaration("declare i8* @memmove(i8*, i8*, i64)") + "\n";
    sb += trimIndent(R"LL(
define i8* @__azora_element_box(i8* %from, i64 %bytes) {
entry:
  %box = call i8* @__azora_alloc(i64 %bytes)
  %copied = call i8* @memcpy(i8* %box, i8* %from, i64 %bytes)
  ret i8* %box
}
define void @__azora_elements_exchange(i8* %a, i8* %b, i64 %bytes) {
entry:
  %held = alloca [128 x i8], align 16
  %kept = getelementptr [128 x i8], [128 x i8]* %held, i64 0, i64 0
  %first = call i8* @memcpy(i8* %kept, i8* %a, i64 %bytes)
  %second = call i8* @memmove(i8* %a, i8* %b, i64 %bytes)
  %third = call i8* @memcpy(i8* %b, i8* %kept, i64 %bytes)
  ret void
}
define i8* @__azora_elements_copy(i8* %raw, i64 %bytes) {
entry:
  %len.ptr = bitcast i8* %raw to i64*
  %len = load i64, i64* %len.ptr
  %held = mul i64 %len, %bytes
  %size = add i64 %held, 8
  %copy = call i8* @__azora_alloc(i64 %size)
  %copied = call i8* @memcpy(i8* %copy, i8* %raw, i64 %size)
  %width = trunc i64 %bytes to i16
  %width.raw = getelementptr i8, i8* %copy, i64 -2
  %width.ptr = bitcast i8* %width.raw to i16*
  store i16 %width, i16* %width.ptr
  ret i8* %copy
}
define void @__azora_elements_apart(i8* %raw, i64 %bytes, i8* %buffer) {
entry:
  %len.ptr = bitcast i8* %raw to i64*
  %len = load i64, i64* %len.ptr
  %data = getelementptr i8, i8* %raw, i64 8
  %slots = bitcast i8* %buffer to i8**
  br label %test
test:
  %i = phi i64 [ 0, %entry ], [ %next, %body ]
  %more = icmp ult i64 %i, %len
  br i1 %more, label %body, label %end
body:
  %offset = mul i64 %i, %bytes
  %at = getelementptr i8, i8* %data, i64 %offset
  %box = call i8* @__azora_element_box(i8* %at, i64 %bytes)
  %slot = getelementptr i8*, i8** %slots, i64 %i
  store i8* %box, i8** %slot, align 1
  %next = add i64 %i, 1
  br label %test
end:
  ret void
}
define void @__azora_elements_open(i8* %raw, i64 %index, i64 %len, i64 %stride) {
entry:
  %data = getelementptr i8, i8* %raw, i64 8
  %offset = mul i64 %index, %stride
  %at = getelementptr i8, i8* %data, i64 %offset
  %to = getelementptr i8, i8* %at, i64 %stride
  %after = sub i64 %len, %index
  %bytes = mul i64 %after, %stride
  %moved = call i8* @memmove(i8* %to, i8* %at, i64 %bytes)
  ret void
}
define i8* @__azora_element_remove(i8* %raw, i64 %index, i1 %transfer) {
entry:
  %len.ptr = bitcast i8* %raw to i64*
  %len = load i64, i64* %len.ptr
  %valid = icmp ult i64 %index, %len
  br i1 %valid, label %found, label %none
none:
  ret i8* null
found:
  %width.raw = getelementptr i8, i8* %raw, i64 -2
  %width.ptr = bitcast i8* %width.raw to i16*
  %width = load i16, i16* %width.ptr
  %inside = icmp ne i16 %width, 0
  %bytes = zext i16 %width to i64
  %stride = select i1 %inside, i64 %bytes, i64 8
  %data = getelementptr i8, i8* %raw, i64 8
  %offset = mul i64 %index, %stride
  %at = getelementptr i8, i8* %data, i64 %offset
  br i1 %inside, label %here, label %slot
here:
  br i1 %transfer, label %box, label %close
box:
  %boxed = call i8* @__azora_element_box(i8* %at, i64 %bytes)
  br label %close
slot:
  %held.ptr = bitcast i8* %at to i8**
  %held = load i8*, i8** %held.ptr, align 1
  br i1 %transfer, label %close, label %asked
asked:
  %drop.raw = getelementptr i8, i8* %raw, i64 -16
  %drop.ptr = bitcast i8* %drop.raw to void (i8*, i64)**
  %drop = load void (i8*, i64)*, void (i8*, i64)** %drop.ptr
  %owned = icmp ne void (i8*, i64)* %drop, null
  br i1 %owned, label %free, label %close
free:
  call void @__azora_free(i8* %held)
  br label %close
close:
  %result = phi i8* [ null, %here ], [ %boxed, %box ], [ %held, %slot ], [ null, %asked ], [ null, %free ]
  %last = sub i64 %len, 1
  %after = sub i64 %last, %index
  %behind = mul i64 %after, %stride
  %next = getelementptr i8, i8* %at, i64 %stride
  %moved = call i8* @memmove(i8* %at, i8* %next, i64 %behind)
  store i64 %last, i64* %len.ptr
  br i1 %inside, label %end, label %empty
empty:
  %tail.offset = mul i64 %last, 8
  %tail = getelementptr i8, i8* %data, i64 %tail.offset
  %tail.ptr = bitcast i8* %tail to i8**
  store i8* null, i8** %tail.ptr, align 1
  br label %end
end:
  ret i8* %result
}
define void @__azora_set_slots_drop(i8* %raw, void (i8*, i64)* %destroy) {
entry:
  %none = icmp eq i8* %raw, null
  br i1 %none, label %end, label %look
look:
  %width.raw = getelementptr i8, i8* %raw, i64 -2
  %width.ptr = bitcast i8* %width.raw to i16*
  %width = load i16, i16* %width.ptr
  %inside = icmp ne i16 %width, 0
  br i1 %inside, label %end, label %slots
slots:
  call void @__azora_set_array_drop(i8* %raw, void (i8*, i64)* %destroy)
  br label %end
end:
  ret void
}
)LL");
    sb += "\n\n";
}

}  // namespace azora
