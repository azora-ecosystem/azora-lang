// WasmCodegen: aggregates and conversions - pack construction, tuples, array
// literals, closures and their bodies, string templates and numeric casts.
#include "backend/wasm_codegen.h"

#include "base/failure.h"
#include "base/text.h"
#include "ir/mangling.h"
#include "ir/text_cleanup.h"

#include <algorithm>
#include <charconv>

namespace azora {

namespace {

/** [values][index], failing as an out-of-range list access does. */
template <class T>
const T& at(const std::vector<T>& values, size_t index) {
    if (index >= values.size()) {
        failWith(FailureKind::IndexOutOfBounds, "Index " + str((long long)index) + " out of bounds for length " +
                                                    str((long long)values.size()));
    }
    return values[index];
}

/** The address [width]-byte element [index] of the array in local [base] sits at. */
std::string elementAddress(const std::string& base, const std::string& index, const std::string& width) {
    return "(i32.add (local.get " + base + ") (i32.add (i32.const 4) (i32.mul " + index + " " + width + ")))";
}

}  // namespace

// A tag and a cleanup index share the first slot. All cases use the same
// erased representation, including cases read through a type parameter.
int32_t WasmCodegen::payloadOffset(size_t index) {
    return (int32_t)(index + 1) * WASM_ERASED_SLOT_BYTES;
}

std::optional<int32_t> WasmCodegen::payloadOffset(const IrExprMember& member) {
    const IrTypeNamed* named = irAs<IrTypeNamed>(typeOf(member.target));
    if (!named || !variantShapes.count(named->name) || !startsWith(member.name, "__")) return std::nullopt;
    size_t index = 0;
    const char* end = member.name.data() + member.name.size();
    auto parsed = std::from_chars(member.name.data() + 2, end, index);
    if (parsed.ec != std::errc{} || parsed.ptr != end) return std::nullopt;
    return payloadOffset(index);
}

std::string WasmCodegen::emitPayload(const std::string& base, int32_t offset, const IrType& type, bool take) {
    std::string address = "(i32.add " + base + " (i32.const " + str(offset) + "))";
    // A wide optional uses the nullable erased-slot representation: zero
    // or a payload cell owned directly by the variant.
    if (wideOptional(type)) return readOptionalCell("(i64.load " + address + ")", type);
    // A wide value is read by value. Its box still belongs to the variant.
    if (!take || wasmType(type) == "v128") return unerase("(i64.load " + address + ")", type);
    std::string slot = newTemp("i32");
    std::string bits = newTemp("i64");
    return unerase(cat({"(block (result i64) (local.set ", slot, " ", address, ") (local.set ", bits,
                        " (i64.load (local.get ", slot, "))) (i64.store (local.get ", slot,
                        ") (i64.const 0)) (local.get ", bits, "))"}), type);
}

std::string WasmCodegen::emitVariantCtor(const IrExprStructCtor& expr, const IrVariantShape& shape) {
    usesAlloc = true;
    std::string block = newTemp("i32");
    std::string base = "(local.get " + block + ")";
    // Evaluate arguments before allocation: an argument can leave through a catch.
    std::string body = "(block (result i32)";
    std::string stores;
    std::string cleanup;
    for (size_t i = 1; i < expr.args.size(); i++) {
        const IrExpr& arg = expr.args[i];
        IrType type = typeOf(arg);
        std::string local = newTemp(wasmType(type));
        body += " (local.set " + local + " " + emitExpr(arg) + ")";
        std::string offset = str(payloadOffset(i - 1));
        std::string value = "(local.get " + local + ")";
        std::string bits = wideOptional(type) ? makeOptionalCell(value, type) : erase(value, type);
        stores += " (i64.store offset=" + offset + " " + base + " " + bits + ")";
        const IrVariantPayload* declared = shape.payload(expr, i);
        const IrTypeNullable* optional = irAs<IrTypeNullable>(type);
        IrType held = optional ? optional->inner : type;
        std::string drop;
        if (wasmType(type) == "v128") drop = "__free";
        else if ((!declared || !declared->borrowed) && isOwnedBlock(held)) drop = ownershipDropName(held);
        else continue;
        cleanup = " (call $" + drop + " (i32.load offset=" + offset + " (local.get $self)))" + cleanup;
    }
    int32_t plan = cleanup.empty() ? 0 : variantCleanups.getOrPut(cleanup, (int32_t)variantCleanups.size() + 1);
    body += " (local.set " + block + " (call $__alloc (i32.const " + str(payloadOffset(expr.args.size() - 1)) + ")))";
    body += " (i32.store " + base + " " + emitExpr(expr.args.front()) + ")";
    body += " (i32.store offset=4 " + base + " (i32.const " + str(plan) + "))";
    return body + stores + " " + base + ")";
}

// Constructors with identical owned slots share a cleanup, even across types.
// Null and the interned names of ordinary errors are outside the heap.
std::string WasmCodegen::renderVariantDrop() {
    usesAlloc = true;
    std::string body = "  (func $__variant_drop (param $self i32)\n"
                       "    (if (i32.lt_u (local.get $self) (global.get $__free_lists)) (then (return)))\n";
    for (const auto& [cleanup, id] : variantCleanups.entries) {
        body += "    (if (i32.eq (i32.load offset=4 (local.get $self)) (i32.const " + str(id) + ")) (then" + cleanup + "))\n";
    }
    return body + "    (call $__free (local.get $self)))\n";
}

std::string WasmCodegen::emitStructCtor(const IrExprStructCtor& expr) {
    auto shape = variantShapes.find(expr.name);
    if (shape != variantShapes.end()) return emitVariantCtor(expr, *shape->second);
    usesAlloc = true;
    std::string t = newTemp("i32");
    std::string sb = "(block (result i32)\n";
    std::string pad = repeat("  ", indent + 1);
    const PackLayout& layout = layoutOf(expr.name);
    auto fieldsEntry = structs.find(expr.name);
    if (fieldsEntry == structs.end()) failWith(FailureKind::NoSuchElement, "Key " + expr.name + " is missing in the map.");
    const std::vector<IrField>& fields = *fieldsEntry->second;
    sb += pad + "(local.set " + t + " (call $__alloc (i32.const " + str(layout.size) + ")))\n";
    size_t mark = unfinished.size();
    unfinished.push_back([t] { return "(call $__free (local.get " + t + "))"; });
    for (size_t i = 0; i < expr.args.size(); i++) {
        // A union's single named member initializes its one shared slot.
        if (unions.count(expr.name) && i > 0) break;
        std::string name = i < expr.fieldNames.size() ? expr.fieldNames[i] : at(fields, i).name;
        const FieldSlot* slot = layout.fields.get(name);
        if (slot == nullptr) fail("pack " + expr.name + " has no field '" + name + "'");
        sb += cat({pad, "(", wasmStore(slot->type), " (i32.add (local.get ", t, ") (i32.const ", str(slot->offset), ")) ",
                   copyWide(emitAs(expr.args[i], slot->type), slot->type), ")\n"});
        auto field = std::find_if(fields.begin(), fields.end(), [&](const IrField& f) { return f.name == name; });
        if (field == fields.end() || !field->ownsValue) continue;
        IrType type = typeOf(expr.args[i]);
        if (const auto* optional = irAs<IrTypeNullable>(type)) type = optional->inner;
        const auto* call = as<IrExprCall>(expr.args[i]);
        bool block = irIs<IrTypePointer>(type) && call && (call->name == "__take" || call->name == "__alloc" || call->name == "__allocBuffer");
        if (!block && !isOwnedBlock(type)) continue;
        unfinished.push_back([this, t, offset = slot->offset, type, block] {
            std::string drop = block ? "__free" : ownershipDropName(type);
            return "(call $" + drop + " (i32.load offset=" + str(offset) + " (local.get " + t + ")))";
        });
    }
    unfinished.resize(mark);
    sb += pad + "(local.get " + t + "))";
    return sb;
}

/**
 * A tuple is a heap aggregate of erased slots: each component takes eight
 * bytes and holds the bits an erased `Any` holds for it, so concrete and
 * erased code share one layout. The `(Int, Int)` built here is the `(K, V)` a
 * generic function reads, wherever the tuple was kept; a `Cent` or a vector is
 * in a cell of its own there, as in any erased slot. A wider component no `Any`
 * stands for (an optional) is stored as itself, in a slot of its width.
 */
std::pair<std::vector<int32_t>, int32_t> WasmCodegen::tupleOffsets(const std::vector<IrType>& types) {
    int32_t end = 0;
    std::vector<int32_t> offsets;
    offsets.reserve(types.size());
    for (const IrType& type : types) {
        offsets.push_back(end);
        end += tupleSlotWidth(type);
    }
    return {offsets, end};
}

/** True for a value an erased slot holds in a cell of its own: a 16-byte integer or a vector. */
bool WasmCodegen::heldInCell(const IrType& type) {
    const IrTypeInteger* integer = irAs<IrTypeInteger>(type);
    return (integer && integer->bits > 64) || irIs<IrTypeVector>(type);
}

int32_t WasmCodegen::tupleSlotWidth(const IrType& type) {
    return heldInCell(type) ? WASM_ERASED_SLOT_BYTES : std::max(WASM_ERASED_SLOT_BYTES, wasmSize(type));
}

/**
 * Whether a tuple of [types] can own a part, whoever built it. Such a tuple
 * says which it does in a word after its last slot: a bit for each.
 */
bool WasmCodegen::tupleMayOwn(const std::vector<IrType>& types) {
    if (!ownsTuples) return false;
    return std::any_of(types.begin(), types.end(), [this](const IrType& type) {
        const IrTypeNullable* optional = irAs<IrTypeNullable>(type);
        const IrType& held = optional ? optional->inner : type;
        return irIs<IrTypeAny>(held) || irIs<IrTypePointer>(held) || isOwnedBlock(held) || heldInCell(type) || wideOptional(type);
    });
}

/** Whether a value of [type], not an optional, is a block of its own, which its owner frees - or, a text, takes one owner from. */
bool WasmCodegen::isOwnedBlock(const IrType& type) const {
    if (irIs<IrTypeArray>(type) || irIs<IrTypeFunction>(type) || irIs<IrTypeString>(type)) return true;
    if (irIs<IrTypeTuple>(type)) return ownsTuples;
    const IrTypeNamed* named = irAs<IrTypeNamed>(type);
    return named && (structs.count(named->name) || specTables.count(named->name) || variantShapes.count(named->name));
}

/** True when a value of [type] travels through an erased `Any` slot as its bits. */
bool WasmCodegen::fitsErasedSlot(const IrType& type) { return wasmSize(type) <= WASM_ERASED_SLOT_BYTES; }

/** Component [index] of a tuple at address [tuple], read as [result]. */
std::string WasmCodegen::emitTupleComponent(const std::string& tuple, const std::vector<IrType>& types, int32_t index,
                                            const IrType& result) {
    const IrType& component = at(types, (size_t)index);
    std::string address = "(i32.add " + tuple + " (i32.const " + str(at(tupleOffsets(types).first, (size_t)index)) + "))";
    if (!fitsErasedSlot(component) && !heldInCell(component)) {
        return coerceWasm(cat({"(", wasmLoad(component), " ", address, ")"}), component, result);
    }
    return coerceWasm(unerase("(i64.load " + address + ")", component), component, result);
}

std::string WasmCodegen::emitTupleLit(const IrExprTupleLit& expr) {
    usesAlloc = true;
    std::vector<IrType> types;
    if (const IrTypeTuple* tuple = irAs<IrTypeTuple>(expr.type)) {
        types = tuple->elements;
    } else {
        for (const IrExpr& element : expr.elements) types.push_back(typeOf(element));
    }
    auto [offsets, size] = tupleOffsets(types);
    std::string t = newTemp("i32");
    bool owner = tupleMayOwn(types);
    int32_t block = owner ? size + WASM_ERASED_SLOT_BYTES : std::max(size, 1);
    std::string sb = "(block (result i32) (local.set " + t + " (call $__alloc (i32.const " + str(block) + ")))";
    if (owner) {
        uint64_t owned = expr.owned;
        for (size_t i = 0; i < types.size() && i < IrExprTupleLit::MOST_OWNED; i++) {
            bool cell = wideOptional(types[i]) || heldInCell(types[i]) || (irIs<IrTypeAny>(types[i]) && crossesInCell(typeOf(expr.elements[i])));
            if (cell) owned |= (uint64_t)1 << i;
        }
        sb += " (i64.store (i32.add (local.get " + t + ") (i32.const " + str(size) + ")) (i64.const " + std::to_string((int64_t)owned) + "))";
    }
    for (size_t i = 0; i < expr.elements.size(); i++) {
        std::string address = "(i32.add (local.get " + t + ") (i32.const " + str(at(offsets, i)) + "))";
        std::string value = copyWide(emitAs(expr.elements[i], types[i]), types[i]);
        if (fitsErasedSlot(types[i]) || heldInCell(types[i])) {
            sb += " (i64.store " + address + " " + erase(value, types[i]) + ")";
        } else {
            sb += cat({" (", wasmStore(types[i]), " ", address, " ", value, ")"});
        }
    }
    sb += " (local.get " + t + "))";
    return sb;
}

// Evaluate the receiver once, then the arguments. A resize may move the block,
// and a removal transfers its result or drops it, never both.
std::optional<std::string> WasmCodegen::arrayMethod(const IrExprMethodCall& expr, const IrTypeArray& array) {
    const std::string& op = expr.name;
    bool insert = op == "insert";
    bool grow = op == "add" || insert;
    bool last = op == "removeLast" || op == "pop";
    bool transfer = last || op == "removeFirst" || op == "removeAt";
    if (op == "isEmpty" || op == "isNotEmpty") {
        std::string length = "(i32.load " + emitExpr(expr.target) + ")";
        return op == "isEmpty" ? "(i32.eqz " + length + ")" : "(i32.ne " + length + " (i32.const 0))";
    }
    bool position = op == "indexOf";
    bool search = op == "contains" || position;
    if (!search && !grow && !transfer && op != "remove" && op != "clear") return std::nullopt;

    usesAlloc = true;
    const IrType& slot = array.element;
    std::string base = newTemp("i32"), count = newTemp("i32"), index = newTemp("i32");
    std::string width = arrayStride(base, slot);
    auto get = [](const std::string& local) { return "(local.get " + local + ")"; };
    std::string code = "(block (result " + (transfer ? wasmType(expr.type) : "i32") + ") ";
    auto set = [&](const std::string& local, const std::string& value) {
        code += "(local.set " + local + " " + value + ") ";
    };
    LentPlace place{"", typeOf(expr.target), typeOf(expr.target), "", ""};
    set(base, grow ? readPlace(expr.target, place) : emitExpr(expr.target));
    if (insert || op == "remove" || op == "removeAt") set(index, emitAs(expr.args.at(0), IrTypes::intType()));
    std::string item;
    if (grow || search) {
        item = newTemp(wasmType(slot));
        std::string value = emitAs(expr.args.at(insert ? 1 : 0), slot);
        set(item, grow ? copyWide(value, slot) : value);
    }
    set(count, "(i32.load " + get(base) + ")");
    std::string at = elementAddress(base, get(index), width);
    if (search) {
        // Reuse ordinary equality (not address equality for computed strings).
        auto local = [&](const std::string& name) -> IrExpr {
            return make(arena, IrExprVar{removePrefix(name, "$"), slot});
        };
        std::string current = newTemp(wasmType(slot));
        std::string same = emitBinary(IrExprBinary{local(current), IrBinaryOp::EQ, local(item), IrTypes::boolean()});
        std::string id = str(blockCounter++);
        set(index, "(i32.const 0)");
        code += "(block $done_" + id + " (loop $search_" + id + " ";
        code += "(br_if $done_" + id + " (i32.ge_u " + get(index) + " " + get(count) + ")) ";
        set(current, "(" + wasmLoad(slot) + " " + at + ")");
        code += "(br_if $done_" + id + " " + same + ") ";
        set(index, "(i32.add " + get(index) + " (i32.const 1))");
        code += "(br $search_" + id + "))) ";
        std::string found = "(i32.lt_u " + get(index) + " " + get(count) + ")";
        return code + (position ? "(select " + get(index) + " (i32.const -1) " + found + ")" : found) + ")";
    }
    std::string after = "(i32.add " + at + " " + width + ")";
    std::string tail = "(i32.mul (i32.sub " + get(count) + " " + get(index) + ") " + width + ")";
    std::string shorter = "(i32.sub " + get(count) + " (i32.const 1))";
    auto drop = [&](const std::string& address) {
        if (array.lent) return std::string();
        const IrTypeNullable* optional = irAs<IrTypeNullable>(slot);
        const IrType& inner = optional ? optional->inner : slot;
        std::string value = "(i32.load " + address + ")";
        if (wideOptional(slot)) return "(call $__free " + value + ") ";
        if (isOwnedBlock(inner)) return "(call $" + ownershipDropName(inner) + " " + value + ") ";
        if (irIs<IrTypeAny>(inner)) return "(call $__replaced " + get(base) + " " + value + " (i32.const 0)) ";
        return std::string();
    };

    if (grow) {
        growsArrays = true;
        if (insert) code += "(if (i32.gt_u " + get(index) + " " + get(count) + ") (then unreachable)) ";
        else set(index, get(count));
        set(base, "(call $__array_room " + get(base) + " " + width + ")");
        code += writePlace(place, get(base)) + " ";
        if (insert) code += "(memory.copy " + after + " " + at + " " + tail + ") ";
        code += "(" + wasmStore(slot) + " " + at + " " + get(item) + ") ";
        code += "(i32.store " + get(base) + " (i32.add " + get(count) + " (i32.const 1))) ";
    } else if (op == "clear") {
        std::string destroy = drop(at);
        if (!destroy.empty()) {
            code += "(block $done (loop $clear (br_if $done (i32.eqz " + get(count) + ")) ";
            set(count, shorter);
            set(index, get(count));
            code += destroy + "(br $clear))) ";
        }
        code += "(i32.store " + get(base) + " (i32.const 0)) ";
    } else {
        if (last) set(index, shorter);
        if (op == "removeFirst") set(index, "(i32.const 0)");
        if (transfer) {
            code += "(if (i32.ge_u " + get(index) + " " + get(count) + ") (then unreachable)) ";
            item = newTemp(wasmType(slot));
            set(item, "(" + wasmLoad(slot) + " " + at + ")");
        } else {
            code += "(if (i32.lt_u " + get(index) + " " + get(count) + ") (then " + drop(at);
        }
        set(count, shorter);
        code += "(memory.copy " + at + " " + after + " " + tail + ") ";
        code += "(i32.store " + get(base) + " " + get(count) + ") ";
        if (transfer) return code + coerceWasm(keepWide(get(item), slot), slot, expr.type) + ")";
        code += ")) ";
    }
    return code + "(i32.const 0))";
}

std::string WasmCodegen::emitArrayLiteral(const IrExprArrayLiteral& expr) {
    for (const IrExpr& element : expr.elements) {
        if (is<IrExprSpread>(element)) return emitSpreadArrayLiteral(expr);
    }
    usesAlloc = true;
    std::string t = newTemp("i32");
    int32_t n = (int32_t)expr.elements.size();
    IrType element = irCast<IrTypeArray>(expr.type).element;
    int32_t stride = wasmSize(element);
    std::string sb = "(block (result i32)\n";
    std::string pad = repeat("  ", indent + 1);
    sb += pad + "(local.set " + t + " (call $__array_alloc (i32.const " + str(n) + ") (i32.const " + str(stride) + ")))\n";
    for (int32_t i = 0; i < n; i++) {
        sb += cat({pad, "(", wasmStore(element), " (i32.add (local.get ", t, ") (i32.const ", str(4 + i * stride), ")) ",
                   copyWide(emitAs(expr.elements[(size_t)i], element), element), ")\n"});
    }
    sb += pad + "(local.get " + t + "))";
    return sb;
}

/** Copy each spread before later arguments can mutate its source. */
std::string WasmCodegen::emitSpreadArrayLiteral(const IrExprArrayLiteral& expr) {
    usesAlloc = true;
    IrType element = irCast<IrTypeArray>(expr.type).element;
    int32_t stride = wasmSize(element);
    std::string raw = newTemp("i32");
    std::string sb = "(block (result i32)\n";
    std::string width = "(i32.const " + str(stride) + ")";
    sb += "(local.set " + raw + " (call $__array_alloc (i32.const 0) " + width + "))\n";
    for (const IrExpr& part : expr.elements) {
        const IrExprSpread* spread = as<IrExprSpread>(part);
        IrType sourceType = spread ? irCast<IrTypeArray>(typeOf(spread->array)).element : IrType();
        std::string value = newTemp(spread != nullptr ? "i32" : wasmType(typeOf(part)));
        sb += "(local.set " + value + " " + emitExpr(spread ? spread->array : part) + ")\n";
        std::string oldLength = newTemp("i32");
        std::string count = newTemp("i32");
        std::string length = newTemp("i32");
        std::string grown = newTemp("i32");
        sb += "(local.set " + oldLength + " (i32.load (local.get " + raw + ")))\n";
        std::string countExpr = spread == nullptr ? "(i32.const 1)" : "(i32.load (local.get " + value + "))";
        sb += "(local.set " + count + " " + countExpr + ")\n";
        sb += "(local.set " + length + " (i32.add (local.get " + oldLength + ") (local.get " + count + ")))\n";
        sb += "(local.set " + grown + " (call $__array_alloc (local.get " + length + ") " + width + "))\n";
        sb += "(memory.copy (i32.add (local.get " + grown + ") (i32.const 4)) " + "(i32.add (local.get " + raw +
              ") (i32.const 4)) (i32.mul (local.get " + oldLength + ") (i32.const " + str(stride) + ")))\n";
        if (spread == nullptr) {
            std::string stored = coerceWasm("(local.get " + value + ")", typeOf(part), element);
            sb += cat({"(", wasmStore(element), " ", elementAddress(grown, "(local.get " + oldLength + ")", width), " ", copyWide(stored, element), ")\n"});
        } else {
            std::string index = newTemp("i32");
            std::string done = index + "_done";
            std::string loop = index + "_copy";
            sb += "(local.set " + index + " (i32.const 0))\n";
            sb += "(block " + done + " (loop " + loop + "\n";
            sb += "(br_if " + done + " (i32.ge_u (local.get " + index + ") (local.get " + count + ")))\n";
            std::string loaded =
                cat({"(", wasmLoad(sourceType), " ", elementAddress(value, "(local.get " + index + ")", arrayStride(value, sourceType)), ")"});
            if (TextCleanup::isText(sourceType)) loaded = keptText(loaded);
            std::string stored = coerceWasm(loaded, sourceType, element);
            std::string offset = "(i32.add (local.get " + oldLength + ") (local.get " + index + "))";
            sb += cat({"(", wasmStore(element), " ", elementAddress(grown, offset, width), " ", copyWide(stored, element), ")\n"});
            sb += "(local.set " + index + " (i32.add (local.get " + index + ") (i32.const 1)))\n";
            sb += "(br " + loop + ")))\n";
        }
        sb += "(call $__free (local.get " + raw + "))\n";
        sb += "(local.set " + raw + " (local.get " + grown + "))\n";
    }
    sb += "(local.get " + raw + "))";
    return sb;
}

/** The `(type …)` name of the callable [type], assigned the first time a closure has it. */
std::string WasmCodegen::closureTypeName(const IrType& type) {
    std::pair<IrType, std::string> entry{type, "__closure_type_" + str((long long)closureTypes.size())};
    return closureTypes.getOrPut(irKey(type), entry).second;
}

std::string WasmCodegen::emitClosure(const IrExprLambda& lambda) {
    if (!irIs<IrTypeFunction>(lambda.type)) fail("lambda has non-callable IR type " + toString(lambda.type));
    std::vector<ClosureCapture> captures = collectCaptures(lambda);
    // The environment records a stable layout tag for destruction by any
    // generation. The callable itself keeps the version-specific code slot.
    int32_t tag = (int32_t)closureFunctions.size();
    int32_t index = (live ? live->tableSize : 0) + tag;
    if (live) {
        live->layout.push_back("closure " + irKey(lambda.type));
        for (const auto& c : captures) {
            live->layout.push_back(str(c.offset) + (c.byRef ? " &" : " ") + irKey(c.type));
        }
    }
    std::string typeName = closureTypeName(lambda.type);
    // Bodies are emitted later, after the enclosing function has changed.
    // References still name its persistent globals. A copy lives in the environment.
    ClosureFunction closureBody{index, &lambda, captures, typeName, reactiveAliases, activeReactiveEffects};
    for (const std::string& name : lambda.valueCaptures.items) closureBody.aliases.remove(name);
    closureFunctions.push_back(std::move(closureBody));
    usesAlloc = true;

    std::string closure = newTemp("i32");
    std::string environment = newTemp("i32");
    int32_t environmentSize = 8;
    if (!captures.empty()) {
        const ClosureCapture& last = captures.back();
        environmentSize = last.offset + (last.byRef ? 4 : wasmSize(last.type));
    }
    std::string sb = "(block (result i32)\n";
    std::string pad = repeat("  ", indent + 1);
    if (environmentSize == 0) {
        sb += pad + "(local.set " + environment + " (i32.const 0))\n";
    } else {
        sb += pad + "(local.set " + environment + " (call $__alloc (i32.const " + str(environmentSize) + ")))\n";
        sb += pad + "(i32.store (local.get " + environment + ") (i32.const 1))\n";
        sb += pad + "(i32.store offset=4 (local.get " + environment + ") (i32.const " + str(tag) + "))\n";
        for (const ClosureCapture& capture : captures) {
            std::string address = wasmAddress(environment, capture.offset);
            if (capture.byRef) {
                sb += pad + "(i32.store " + address + " (local.get $" + capture.box + "))\n";
            } else {
                // A copy of a lazy value is of the value, not of the promise of one.
                const IrExpr* initializer = lambda.captureInitializers.get(capture.name);
                std::string value = emitAs(initializer ? *initializer : IrExpr(make(arena, IrExprVar{capture.name, capture.type})), capture.type);
                sb += cat({pad, "(", wasmStore(capture.type), " ", address, " ", copyWide(value, capture.type), ")\n"});
            }
        }
    }
    sb += pad + "(local.set " + closure + " (call $__alloc (i32.const 8)))\n";
    sb += pad + "(i32.store (local.get " + closure + ") (i32.const " + str(index) + "))\n";
    sb += pad + "(i32.store (i32.add (local.get " + closure + ") (i32.const 4)) (local.get " + environment + "))\n";
    sb += pad + "(local.get " + closure + "))";
    return sb;
}

std::string WasmCodegen::emitClosureFunction(const ClosureFunction& closure) {
    const IrExprLambda& lambda = *closure.lambda;
    reactiveAliases = closure.aliases;
    activeReactiveEffects = closure.effects;
    emittingReactiveEffect = false;
    locals.clear();
    localIrTypes.clear();
    boxedLocals.clear();
    reservedLocals.clear();
    collectDeclaredNames(lambda.body, reservedLocals);
    for (const auto& capture : closure.captures) reservedLocals.add(capture.name);
    wideOwners.clear();
    tempCounter = 0;
    blockCounter = 0;
    loopStack.clear();
    labelTargets.clear();
    params.clear();
    for (const IrParam& param : lambda.params) params.add(param.first);
    params.add("__env");
    for (const IrParam& param : lambda.params) localIrTypes.set(param.first, param.second);
    localIrTypes.set("__env", closureEnvironment());
    currentReturnType = irCast<IrTypeFunction>(lambda.type).ret;
    // A lambda body is a function of its own: a handler around the place it
    // was written does not enclose the place it runs.
    currentIsFailable = false;
    errorHandlers.clear();
    lentParameters.clear();
    for (size_t i = 0; i < lambda.params.size(); i++) {
        if (handsBack(irCast<IrTypeFunction>(lambda.type), (int32_t)i)) lentParameters.emplace_back(i, lambda.params[i]);
    }
    prepareDefers(lambda.body);

    out.clear();
    indent = 2;
    for (const ClosureCapture& capture : closure.captures) {
        if (capture.byRef) {
            std::string box = "__capture_ref_" + capture.name;
            declareLocal(box, IrTypes::intType());
            localIrTypes.set(capture.name, capture.type);
            boxedLocals.set(capture.name, box);
            line("(local.set $" + box + " (i32.load " + wasmAddress("$__env", capture.offset) + "))");
        } else {
            std::string box = "__capture_value_" + capture.name;
            declareLocal(box, IrTypes::intType());
            localIrTypes.set(capture.name, capture.type);
            boxedLocals.set(capture.name, box);
            line("(local.set $" + box + " " + wasmAddress("$__env", capture.offset) + ")");
        }
    }
    lazyLocals.clear();
    for (const ClosureCapture& capture : closure.captures) {
        if (capture.lazy) lazyLocals.set(capture.name, capturedLazy(capture.name, *capture.lazy));
    }
    gatherBorrowed(lambda.body);
    for (const IrParam& param : lambda.params) boxParameter(param);
    for (const IrStmt& stmt : lambda.body) emitStmt(stmt);
    if (!endsWithTerminator(lambda.body)) {
        std::string deferred = exitCode(false);
        if (!deferred.empty()) line(deferred);
    }
    std::string body = finishBody(currentReturnType);

    std::string sig = "  (func $__closure_" + str(closure.index);
    for (const IrParam& param : lambda.params) sig += cat({" (param $", param.first, " ", wasmType(param.second), ")"});
    sig += " (param $__env i32)";
    IrType returnType = irCast<IrTypeFunction>(lambda.type).ret;
    if (hasFunctionResult(returnType)) sig += cat({" (result ", wasmType(returnType), ")"});
    sig += "\n";
    for (const auto& [name, type] : locals) {
        if (!params.contains(name)) sig += "    (local $" + name + " " + type + ")\n";
    }
    sig += body;
    sig += "  )\n";
    return sig;
}

std::vector<WasmCodegen::ClosureCapture> WasmCodegen::collectCaptures(const IrExprLambda& lambda) {
    OrderedSet<std::string> declared;
    OrderedSet<std::string> references;
    for (const IrParam& param : lambda.params) declared.add(param.first);
    collectDeclaredNames(lambda.body, declared);
    collectReferencedVars(lambda.body, references);

    int32_t offset = 8;
    std::vector<ClosureCapture> captures;
    auto add = [&](ClosureCapture capture) {
        offset = alignTo(offset, capture.byRef ? 4 : wasmAlignment(capture.type));
        capture.offset = offset;
        offset += capture.byRef ? 4 : wasmSize(capture.type);
        captures.push_back(std::move(capture));
    };
    for (const std::string& name : references.items) {
        if (declared.contains(name)) continue;
        if (const ReactiveStorage* storage = reactiveAliases.get(name)) {
            if (lambda.valueCaptures.contains(name)) add(ClosureCapture{name, storage->type});
            continue;
        }
        if (!localIrTypes.contains(name)) continue;
        IrType storedType = *localIrTypes.get(name);
        if (!lambda.allCapturesByRef && !lambda.byRefCaptures.contains(name)) {
            add(ClosureCapture{name, storedType});
            continue;
        }
        const std::string* box = boxedLocals.get(name);
        if (!box) fail("'" + name + "' is borrowed by a closure and has no place in memory");
        const LazyLocal* lazy = lazyLocals.get(name);
        add(ClosureCapture{name, storedType, 0, true, *box, lazy ? std::make_shared<const LazyLocal>(*lazy) : nullptr});
        if (lazy) captureLazy(name, *lazy, add);
    }
    return captures;
}

std::string WasmCodegen::emitTemplate(const IrExprStringTemplate& expr) { return templateText(expr).text; }

/**
 * The parts folded left to right with the concat helper. Each part's text
 * built for the template, and each partial result, is freed once joined on.
 */
WasmCodegen::TextPiece WasmCodegen::templateText(const IrExprStringTemplate& expr) {
    std::optional<TextPiece> acc;
    for (const IrTemplatePart& part : expr.parts) {
        TextPiece piece = part.isLiteral ? TextPiece{"(i32.const " + str(internString(part.text)) + ")"} : textOf(part.expr);
        acc = acc ? joinText(*acc, piece) : piece;
    }
    if (!acc) return TextPiece{"(i32.const " + str(internString("")) + ")"};
    return *acc;
}

/** [left] and [right] joined into a new string; the text either side built for it is freed once joined. */
WasmCodegen::TextPiece WasmCodegen::joinText(const TextPiece& left, const TextPiece& right) {
    usesAlloc = true;
    usesConcat = true;
    TextPiece a = heldText(left);
    TextPiece b = heldText(right);
    std::string joined = "(call $__str_concat " + a.text + " " + b.text + ")";
    if (a.built.empty() && b.built.empty()) return TextPiece{joined, true};
    std::string t = newTemp("i32");
    std::string frees;
    for (const TextPiece* piece : {&a, &b}) {
        if (!piece->built.empty()) frees += " " + freeText(piece->built);
    }
    return TextPiece{cat({"(block (result i32) (local.set ", t, " ", joined, ")", frees, " (local.get ", t, "))"}), true, "(local.get " + t + ")"};
}

/** [piece] with its fresh allocation kept in a temporary, so it can be freed after use. */
WasmCodegen::TextPiece WasmCodegen::heldText(const TextPiece& piece) {
    if (!piece.fresh || !piece.built.empty()) return piece;
    std::string t = newTemp("i32");
    return TextPiece{"(local.tee " + t + " " + piece.text + ")", true, "(local.get " + t + ")"};
}

/** Whether [expr] joins two texts with the concat helper: the binary operations emitBinary's String ADD writes. */
bool WasmCodegen::concatenates(const IrExprBinary& expr) {
    if (expr.op != IrBinaryOp::ADD || !irIs<IrTypeString>(expr.type)) return false;
    IrType leftType = typeOf(expr.left);
    IrType rightType = typeOf(expr.right);
    if (irIs<IrTypeVector>(leftType) && irIs<IrTypeVector>(rightType)) return false;
    // An erased side is narrowed first (emitBinary).
    return irIs<IrTypeAny>(leftType) == irIs<IrTypeAny>(rightType);
}

/** Converts [expr] to a string pointer for interpolation; the caller keeps it (textOf). */
std::string WasmCodegen::stringify(const IrExpr& expr) { return textOf(expr).text; }

/**
 * [expr] as interpolation writes it: a nullable renders as what it holds, or
 * `null`. A template or a concatenation builds its string for this use alone,
 * and so does a value converted to text.
 */
WasmCodegen::TextPiece WasmCodegen::textOf(const IrExpr& expr) {
    if (const IrExprStringTemplate* t = as<IrExprStringTemplate>(expr)) return templateText(*t);
    if (const IrExprBinary* b = as<IrExprBinary>(expr); b && concatenates(*b)) return joinText(textOf(b->left), textOf(b->right));
    IrType type = typeOf(expr);
    // An erased value does not say what it is; textOfValue refuses it.
    if (irIs<IrTypeAny>(type)) return textOfValue(emitExpr(expr), type);
    if (TextCleanup::buildsText(expr)) return TextPiece{emitExpr(expr), true};
    // One the program built for this use, on some path at least.
    bool loose = TextCleanup::looseText(expr);
    if (!irIs<IrTypeNullable>(type)) return loose ? TextPiece{emitExpr(expr), true} : textOfValue(emitExpr(expr), type);
    // A nullable renders as what it holds, or as `null`, as it prints.
    OpenNullable opened = openNullable(emitExpr(expr), type);
    TextPiece text = textOfValue(opened.held, nullableInner(irCast<IrTypeNullable>(type)));
    std::string absent = "(i32.const " + str(internString("null")) + ")";
    if (!text.fresh) {
        std::string shown = cat({"(block (result i32) ", opened.set, " (if (result i32) ", opened.present, " (then ", text.text, ") (else ", absent, ")))"});
        return loose ? TextPiece{shown, true, opened.held} : TextPiece{shown};
    }
    // `null` is a constant: nothing was built on that path.
    std::string built = newTemp("i32");
    return TextPiece{cat({"(block (result i32) ", opened.set, " (if (result i32) ", opened.present, " (then (local.tee ", built, " ", text.text,
                          ")) (else (local.set ", built, " (i32.const 0)) ", absent, ")))"}),
                     true, "(local.get " + built + ")"};
}

/** [value], a value of [type], rendered as a string the caller keeps (textOfValue). */
std::string WasmCodegen::stringifyValue(const std::string& value, const IrType& type) { return textOfValue(value, type).text; }

/** [value], a value of [type], rendered as a string; a conversion builds the text for this use alone. */
WasmCodegen::TextPiece WasmCodegen::textOfValue(const std::string& value, const IrType& type) {
    if (irIs<IrTypeString>(type)) return TextPiece{value};
    if (irIs<IrTypeBool>(type)) {
        std::string whenTrue = str(internString("true"));
        std::string whenFalse = str(internString("false"));
        return TextPiece{"(if (result i32) " + value + " (then (i32.const " + whenTrue + ")) (else (i32.const " + whenFalse + ")))"};
    }
    if (irIs<IrTypeChar>(type)) {
        useUtf8();
        return TextPiece{"(call $__char_to_str " + value + ")", true};
    }
    if (isWide(type)) {
        usesAlloc = true;
        usesWide = true;
        return TextPiece{"(call $__w_to_str " + value + " (i32.const " + (irEquals(type, IrTypes::cent()) ? "1" : "0") + "))", true};
    }
    // An unsigned value is its magnitude; a narrow one is first cut to its width.
    if (isUnsignedNumber(type)) {
        usesAlloc = true;
        usesLongToStr = true;
        std::string wide = wasmType(type) == "i64" ? value : "(i64.extend_i32_u " + unsignedBits(value, type) + ")";
        return TextPiece{"(call $__ulong_to_str " + wide + ")", true};
    }
    // A pack that says nothing about how it prints renders as its type name.
    if (const IrTypeNamed* named = irAs<IrTypeNamed>(type); named && structs.contains(named->name)) {
        return TextPiece{cat({"(block (result i32) (drop ", value, ") (i32.const ", str(internString(named->name)), "))"})};
    }
    if (irIs<IrTypeUnit>(type)) {
        return TextPiece{cat({"(block (result i32) (drop ", value, ") (i32.const ", str(internString("Unit")), "))"})};
    }
    if (!IrTypes::isInteger(type) && !IrTypes::isFloat(type)) fail("the WebAssembly target cannot write a value of type " + toString(type) + " as text");
    std::string scalar = wasmType(type);
    if (scalar == "i32") {
        usesAlloc = true;
        usesIntToStr = true;
        return TextPiece{"(call $__int_to_str " + value + ")", true};
    }
    if (scalar == "i64") {
        usesAlloc = true;
        usesLongToStr = true;
        return TextPiece{"(call $__long_to_str " + value + ")", true};
    }
    // A real number is written by the core library's `_doubleText` / `_floatText`, as on every target: always a new String.
    if (scalar == "f64") return TextPiece{"(call $" + std::string(Intrinsics::DOUBLE_TEXT) + " " + value + ")", true};
    if (scalar == "f32") return TextPiece{"(call $" + std::string(Intrinsics::FLOAT_TEXT) + " " + value + ")", true};
    fail("the WebAssembly target cannot write a value of type " + toString(type) + " as text");
}

std::string WasmCodegen::emitNumCast(const IrExprNumCast& expr) {
    IrType fromType = typeOf(expr.value);
    if (irIs<IrTypeVector>(fromType) && irIs<IrTypeVector>(expr.type)) return emitVectorCast(emitExpr(expr.value), fromType, expr.type);
    // A pack as a spec it implements is the view of it.
    if (seenThroughView(fromType, expr.type)) return emitAs(expr.value, expr.type);
    // What a view shows, once its type id was found to be that pack's (see typeAnswer).
    if (const IrTypeNamed* pack = irAs<IrTypeNamed>(expr.type); pack && isSpecValue(fromType) && specTypeIds.count(pack->name)) {
        return "(i32.load offset=4 " + emitExpr(expr.value) + ")";
    }
    // Casting an erased value names the type it already holds.
    if (irIs<IrTypeAny>(fromType) || irIs<IrTypeAny>(expr.type)) return emitAs(expr.value, expr.type);
    // Unwrapping a narrowed nullable, or wrapping a value into one.
    if (isFlagged(fromType) || isFlagged(expr.type)) return emitAs(expr.value, expr.type);
    // To or from 128 bits: the runtime widens, truncates and converts.
    if ((isWide(fromType) || isWide(expr.type)) && isNumericWasm(fromType) && isNumericWasm(expr.type)) {
        return wideConversion(emitExpr(expr.value), fromType, expr.type);
    }
    std::string from = numPrefix(fromType);
    std::string to = numPrefix(expr.type);
    std::string v = emitExpr(expr.value);
    bool u = isUnsigned(fromType);
    std::string s = u ? "u" : "s";
    if (from == to) return v;
    if ((from == "f32" || from == "f64") && (to == "i32" || to == "i64")) return realToInteger(v, fromType, expr.type);
    std::string conv;
    if (from == "i32" && to == "i64") {
        conv = "i64.extend_i32_" + s;
    } else if (from == "i64" && to == "i32") {
        conv = "i32.wrap_i64";
    } else if (from == "i32" && to == "f64") {
        conv = "f64.convert_i32_" + s;
    } else if (from == "i32" && to == "f32") {
        conv = "f32.convert_i32_" + s;
    } else if (from == "i64" && to == "f64") {
        conv = "f64.convert_i64_" + s;
    } else if (from == "i64" && to == "f32") {
        conv = "f32.convert_i64_" + s;
    } else if (from == "f32" && to == "f64") {
        conv = "f64.promote_f32";
    } else if (from == "f64" && to == "f32") {
        conv = "f32.demote_f64";
    } else {
        return v;
    }
    return "(" + conv + " " + v + ")";
}

}  // namespace azora
