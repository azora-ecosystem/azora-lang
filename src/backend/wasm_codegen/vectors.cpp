// WasmCodegen: the SIMD vectors of std.simd as WebAssembly's `v128`.
//
// WebAssembly's SIMD is 128 bits wide: every 128-bit shape is one `v128`, and
// the 256-bit ones do not compile for it. Most operations are one SIMD
// instruction. What the instruction set lacks goes lane by lane - an 8-bit
// lane product, a shift whose count differs between lanes, a conversion
// between 64-bit integer and Double lanes - and computes what the other
// targets compute: a sum adds halves first, a minimum keeps `self` unless
// `rhs` is smaller, a real lane converted to an integer saturates. A shift
// count outside the lane's width and a lane or element outside its vector or
// array trap, as every failure here does.
#include "backend/wasm_codegen.h"

#include "base/failure.h"
#include "base/text.h"
#include "ir/mangling.h"

#include <functional>

namespace azora {

namespace {

/** How a vector type computes in WebAssembly. */
struct Shape {
    std::string name;     // `i32x4`, `f64x2`, …
    std::string integer;  // the integer shape with lanes as wide: a mask's
    std::string scalar;   // the WebAssembly type a lane is read as
    IrType lane;
    int32_t lanes = 0;
    int32_t bytes = 0;
    bool real = false;
    bool isUnsigned = false;
};

Shape shapeOf(const IrType& type) {
    const IrTypeVector& vector = irCast<IrTypeVector>(type);
    Shape shape;
    shape.lane = vector.element;
    shape.lanes = vector.lanes;
    shape.bytes = IrTypes::laneBytes(type);
    if (shape.lanes * shape.bytes != 16) {
        fail(std::string("WebAssembly's SIMD is 128 bits wide, so a ") + vector.name +
             " (256 bits) does not compile for it; write two 128-bit vectors");
    }
    shape.real = IrTypes::isFloat(vector.element);
    const IrTypeInteger* integer = irAs<IrTypeInteger>(vector.element);
    shape.isUnsigned = integer && !integer->isSigned;
    shape.integer = "i" + str((long long)(shape.bytes * 8)) + "x" + str((long long)shape.lanes);
    shape.name = shape.real ? (shape.bytes == 4 ? "f32x4" : "f64x2") : shape.integer;
    shape.scalar = shape.real ? (shape.bytes == 4 ? "f32" : "f64") : shape.bytes == 8 ? "i64" : "i32";
    return shape;
}

/** Lane [lane] of the vector [vector] as a value of its lane type: a narrow integer extended by its signedness. */
std::string extract(const Shape& shape, int32_t lane, const std::string& vector) {
    std::string suffix = shape.bytes < 4 ? (shape.isUnsigned ? "_u" : "_s") : "";
    return "(" + shape.name + ".extract_lane" + suffix + " " + str((long long)lane) + " " + vector + ")";
}

/** A comparison of two integer vectors of [shape] (`lt`, `le`, …), signed or unsigned by the lanes. */
std::string integerCompare(const Shape& shape, const std::string& predicate, const std::string& a, const std::string& b) {
    if (predicate == "eq" || predicate == "ne") return "(" + shape.integer + "." + predicate + " " + a + " " + b + ")";
    if (shape.bytes == 8 && shape.isUnsigned) {
        // 64-bit lanes compare signed only: flipping the top bit orders unsigned values as signed ones.
        std::string top = "(v128.const i64x2 0x8000000000000000 0x8000000000000000)";
        return "(i64x2." + predicate + "_s (v128.xor " + a + " " + top + ") (v128.xor " + b + " " + top + "))";
    }
    return "(" + shape.integer + "." + predicate + (shape.isUnsigned ? "_u " : "_s ") + a + " " + b + ")";
}

/** A comparison of two vectors of [shape], as a mask with every bit set where it holds. */
std::string compare(const Shape& shape, const std::string& predicate, const std::string& a, const std::string& b) {
    if (shape.real) return "(" + shape.name + "." + predicate + " " + a + " " + b + ")";
    return integerCompare(shape, predicate, a, b);
}

/** `(v128.const i8x16 …)` of the byte indices [indices]. */
std::string bytes(const std::vector<int32_t>& indices) {
    std::string out = "(v128.const i8x16";
    for (int32_t index : indices) out += " " + str((long long)index);
    return out + ")";
}

}  // namespace

/**
 * Whether a value of [type] crosses an erased slot in a heap cell: a 128-bit
 * integer or a vector, wider than the slot's eight bytes, or an optional whose
 * null needs a flag. A `Quad` here is a `Double`, in the slot itself.
 */
// static
bool WasmCodegen::crossesInCell(const IrType& type) { return IrTypes::crossesInCell(type) && !irIs<IrTypeQuad>(type); }

/**
 * What the cell holds that a field declared [stored], and [concrete] in this
 * pack, has the address of: the field itself, a `T`, or what a `T?` holds when
 * it holds anything. The address is the first eight bytes of either, and zero
 * when there is no cell. None for a field that needs no cell.
 */
// static
std::optional<IrType> WasmCodegen::cellOf(const IrType& concrete, const IrType& stored) {
    if (wideOptional(stored)) return irCast<IrTypeNullable>(stored).inner;
    if (irIs<IrTypeAny>(stored)) return crossesInCell(concrete) ? std::optional<IrType>(concrete) : std::nullopt;
    const IrTypeNullable* seen = irAs<IrTypeNullable>(concrete);
    const IrTypeNullable* slot = irAs<IrTypeNullable>(stored);
    return seen && slot && irIs<IrTypeAny>(slot->inner) && crossesInCell(seen->inner) ? std::optional<IrType>(seen->inner) : std::nullopt;
}

/** Whether [type] is an optional of a sixteen-byte value, which holds the address of a cell of its own. */
// static
bool WasmCodegen::wideOptional(const IrType& type) {
    const IrTypeNullable* optional = irAs<IrTypeNullable>(type);
    return optional && crossesInCell(nullableInner(*optional));
}

/** [vector] with lane [lane] read through a lane index the program computes, checked against the lanes. */
std::string WasmCodegen::vectorLaneAt(const IrType& type, const std::string& vector, const std::string& index) {
    Shape shape = shapeOf(type);
    std::string at = newTemp("i32");
    // The lane's bytes moved to the front, then read as lane 0.
    std::vector<int32_t> within;
    for (int32_t i = 0; i < 16; i++) within.push_back(i < shape.bytes ? i : 0);
    std::string indices = "(i8x16.add (i8x16.splat (i32.mul (local.get " + at + ") (i32.const " + str((long long)shape.bytes) + "))) " + bytes(within) + ")";
    return cat({"(block (result ", shape.scalar, ") (local.set ", at, " ", index, ") (if (i32.ge_u (local.get ", at, ") (i32.const ",
                str((long long)shape.lanes), ")) (then unreachable)) ", extract(shape, 0, "(i8x16.swizzle " + vector + " " + indices + ")"), ")"});
}

/** A vector of [type] made lane by lane: lane i is [laneValue](i), from the vectors [operands] held in temporaries. */
std::string WasmCodegen::vectorLaneWise(const IrType& type, const std::vector<std::string>& operands,
                                        const std::function<std::string(const std::vector<std::string>&, int32_t)>& laneValue,
                                        const IrType& result) {
    Shape shape = shapeOf(type);
    Shape out = shapeOf(result);
    std::string sets;
    std::vector<std::string> held;
    for (const std::string& operand : operands) {
        std::string temp = newTemp("v128");
        sets += "(local.set " + temp + " " + operand + ") ";
        held.push_back("(local.get " + temp + ")");
    }
    std::string made = "(" + out.name + ".splat (" + out.scalar + ".const 0))";
    for (int32_t i = 0; i < shape.lanes; i++) {
        std::vector<std::string> lanes;
        for (const std::string& vector : held) lanes.push_back(extract(shape, i, vector));
        made = "(" + out.name + ".replace_lane " + str((long long)i) + " " + made + " " + laneValue(lanes, i) + ")";
    }
    return "(block (result v128) " + sets + made + ")";
}

std::string WasmCodegen::emitVectorBinary(const IrExprBinary& expr) {
    IrType type = typeOf(expr.left);
    Shape shape = shapeOf(type);
    std::string left = emitExpr(expr.left);
    if (isShift(expr.op)) return emitVectorShift(expr, type, left);
    std::string right = emitExpr(expr.right);
    std::string op;
    switch (expr.op) {
    case IrBinaryOp::EQ:
    case IrBinaryOp::NEQ: {
        std::string all = "(" + shape.integer + ".all_true " + compare(shape, "eq", left, right) + ")";
        return expr.op == IrBinaryOp::EQ ? all : "(i32.eqz " + all + ")";
    }
    case IrBinaryOp::ADD: op = shape.name + ".add"; break;
    case IrBinaryOp::SUB: op = shape.name + ".sub"; break;
    case IrBinaryOp::MUL:
        if (shape.name == "i8x16") {
            // No 8-bit lane product: each lane's low eight bits of the 32-bit one.
            return vectorLaneWise(type, {left, right}, [](const std::vector<std::string>& l, int32_t) { return "(i32.mul " + l[0] + " " + l[1] + ")"; },
                                  type);
        }
        op = shape.name + ".mul";
        break;
    case IrBinaryOp::DIV:
        if (!shape.real) fail("integer lanes have no vector division");
        op = shape.name + ".div";
        break;
    case IrBinaryOp::BIT_AND: op = "v128.and"; break;
    case IrBinaryOp::BIT_OR: op = "v128.or"; break;
    case IrBinaryOp::BIT_XOR: op = "v128.xor"; break;
    default: fail(std::string("WebAssembly cannot apply ") + name(expr.op) + " to a vector");
    }
    return "(" + op + " " + left + " " + right + ")";
}

/** `left << right`, `>>` or `>>>`: every lane's count is checked against the lane's width first. */
std::string WasmCodegen::emitVectorShift(const IrExprBinary& expr, const IrType& type, const std::string& left) {
    Shape shape = shapeOf(type);
    int32_t width = shape.bytes * 8;
    std::string kind = expr.op == IrBinaryOp::SHL ? "shl" : shape.isUnsigned || expr.op == IrBinaryOp::USHR ? "shr_u" : "shr_s";
    std::string value = newTemp("v128");
    std::string counts = newTemp("v128");
    std::string sets = "(local.set " + value + " " + left + ") (local.set " + counts + " " + emitExpr(expr.right) + ") ";
    // Unsigned, a negative count is as far outside as a large one.
    Shape unsignedShape = shape;
    unsignedShape.isUnsigned = true;
    std::string limit = "(" + shape.integer + ".splat (" + (shape.bytes == 8 ? "i64" : "i32") + ".const " + str((long long)width) + "))";
    std::string check = "(if (v128.any_true " + integerCompare(unsignedShape, "ge", "(local.get " + counts + ")", limit) + ") (then unreachable)) ";
    // One count for every lane - a lane value standing for itself - is the instruction's own operand.
    const IrExprCall* splat = as<IrExprCall>(expr.right);
    if (splat && splat->name == Intrinsics::SIMD_SPLAT) {
        std::string count = extract(unsignedShape, 0, "(local.get " + counts + ")");
        if (shape.bytes == 8) count = "(i32.wrap_i64 " + count + ")";
        return "(block (result v128) " + sets + check + "(" + shape.integer + "." + kind + " (local.get " + value + ") " + count + "))";
    }
    std::string laneWise = vectorLaneWise(
        type, {"(local.get " + value + ")", "(local.get " + counts + ")"},
        [&](const std::vector<std::string>& lanes, int32_t) { return "(" + shape.scalar + "." + kind + " " + lanes[0] + " " + lanes[1] + ")"; },
        type);
    return "(block (result v128) " + sets + check + laneWise + ")";
}

std::string WasmCodegen::emitVectorUnary(const IrExprUnary& expr) {
    Shape shape = shapeOf(expr.type);
    std::string operand = emitExpr(expr.operand);
    if (expr.op == IrUnaryOp::BIT_NOT) return "(v128.not " + operand + ")";
    return "(" + shape.name + ".neg " + operand + ")";
}

std::string WasmCodegen::emitVectorCast(const std::string& value, const IrType& from, const IrType& to) {
    Shape source = shapeOf(from);
    Shape target = shapeOf(to);
    if (!source.real && !target.real) return value;  // the same lanes, read with the other signedness
    if (source.bytes == 4) {
        if (target.real) return "(f32x4.convert_i32x4_" + std::string(source.isUnsigned ? "u " : "s ") + value + ")";
        return "(i32x4.trunc_sat_f32x4_" + std::string(target.isUnsigned ? "u " : "s ") + value + ")";
    }
    // 64-bit lanes and Doubles convert lane by lane.
    std::string op = target.real ? std::string("f64.convert_i64_") + (source.isUnsigned ? "u" : "s")
                                 : std::string("i64.trunc_sat_f64_") + (target.isUnsigned ? "u" : "s");
    return vectorLaneWise(from, {value}, [&](const std::vector<std::string>& lanes, int32_t) { return "(" + op + " " + lanes[0] + ")"; }, to);
}

/** `value as* T` between numbers or vectors of one size: the same bits, read as the other type. */
std::string WasmCodegen::emitBitCast(const IrExprCall& expr) {
    if (expr.args.size() != 1) fail(std::string(Intrinsics::BIT_CAST) + " takes one argument");
    std::string value = emitExpr(expr.args[0]);
    std::string from = wasmType(typeOf(expr.args[0]));
    std::string to = wasmType(expr.type);
    if (from == to) return value;
    if ((from == "f32" && to == "i32") || (from == "i32" && to == "f32") || (from == "f64" && to == "i64") ||
        (from == "i64" && to == "f64")) {
        return "(" + to + ".reinterpret_" + from + " " + value + ")";
    }
    fail("as* cannot read a " + from + " as a " + to);
}

std::string WasmCodegen::emitVectorCall(const IrExprCall& expr) {
    const std::string& op = expr.name;
    std::vector<IrType> types;
    for (const IrExpr& argument : expr.args) types.push_back(typeOf(argument));
    IrType type = op == Intrinsics::SIMD_SELECT ? types.at(1) : !types.empty() && irIs<IrTypeVector>(types[0]) ? types[0] : expr.type;
    Shape shape = shapeOf(type);
    auto argument = [&](size_t i) { return emitExpr(expr.args.at(i)); };
    auto lane = [&](size_t i) { return emitAs(expr.args.at(i), shape.lane); };
    auto temp = [&](const std::string& value, std::string& sets) {
        std::string held = newTemp("v128");
        sets += "(local.set " + held + " " + value + ") ";
        return "(local.get " + held + ")";
    };

    if (op == Intrinsics::SIMD_SPLAT) return "(" + shape.name + ".splat " + lane(0) + ")";
    if (op == Intrinsics::SIMD_MAKE) {
        std::string made = "(" + shape.name + ".splat " + lane(0) + ")";
        for (size_t i = 1; i < expr.args.size(); i++) made = "(" + shape.name + ".replace_lane " + str((long long)i) + " " + made + " " + lane(i) + ")";
        return made;
    }
    if (op == Intrinsics::SIMD_LOAD || op == Intrinsics::SIMD_STORE) {
        // Elements at ..< at + lanes of the array, each inside it, or a trap.
        size_t arrayAt = op == Intrinsics::SIMD_LOAD ? 0 : 1;
        std::string base = newTemp("i32");
        std::string at = newTemp("i32");
        std::string sets = "(local.set " + base + " " + argument(arrayAt) + ") (local.set " + at + " " + emitAs(expr.args.at(arrayAt + 1), IrTypes::intType()) + ") ";
        std::string check = "(if (i32.or (i32.lt_s (local.get " + at + ") (i32.const 0)) (i32.gt_s (local.get " + at + ") (i32.sub (i32.load (local.get " + base +
                            ")) (i32.const " + str((long long)shape.lanes) + ")))) (then unreachable)) ";
        std::string address = "(i32.add (i32.add (local.get " + base + ") (i32.const 4)) (i32.mul (local.get " + at + ") (i32.const " +
                              str((long long)shape.bytes) + ")))";
        std::string alignment = " align=" + str((long long)shape.bytes) + " ";
        if (op == Intrinsics::SIMD_LOAD) return "(block (result v128) " + sets + check + "(v128.load" + alignment + address + "))";
        std::string vector = temp(argument(0), sets);
        return "(block (result i32) " + sets + check + "(v128.store" + alignment + address + " " + vector + ") (i32.const 0))";
    }
    if (op == Intrinsics::SIMD_LANE || op == Intrinsics::SIMD_WITH) {
        // A lane written as a number was checked when the program was; any other is checked here.
        const IrExprIntLiteral* literal = as<IrExprIntLiteral>(expr.args.at(1));
        if (op == Intrinsics::SIMD_LANE) {
            if (literal) return extract(shape, (int32_t)literal->value, argument(0));
            return vectorLaneAt(type, argument(0), emitAs(expr.args.at(1), IrTypes::intType()));
        }
        if (literal) return "(" + shape.name + ".replace_lane " + str((long long)literal->value) + " " + argument(0) + " " + lane(2) + ")";
        std::string sets;
        std::string vector = temp(argument(0), sets);
        std::string at = newTemp("i32");
        sets += "(local.set " + at + " " + emitAs(expr.args.at(1), IrTypes::intType()) + ") ";
        std::string replacement = "(" + shape.name + ".splat " + lane(2) + ")";
        std::string lanes = "(v128.const " + shape.integer;
        for (int32_t i = 0; i < shape.lanes; i++) lanes += " " + str((long long)i);
        lanes += ")";
        std::string index = shape.bytes == 8 ? "(i64.extend_i32_u (local.get " + at + "))" : "(local.get " + at + ")";
        std::string chosen = "(" + shape.integer + ".eq " + lanes + " (" + shape.integer + ".splat " + index + "))";
        return "(block (result v128) " + sets + "(if (i32.ge_u (local.get " + at + ") (i32.const " + str((long long)shape.lanes) +
               ")) (then unreachable)) (v128.bitselect " + replacement + " " + vector + " " + chosen + "))";
    }
    if (op == Intrinsics::SIMD_SUM) {
        // Halves first: the upper half moved onto the lower one and added, until one lane is left.
        std::string sets;
        std::string vector = temp(argument(0), sets);
        for (int32_t half = shape.lanes / 2; half >= 1; half /= 2) {
            std::vector<int32_t> indices;
            for (int32_t k = 0; k < 16; k++) indices.push_back(k < half * shape.bytes ? k + half * shape.bytes : k);
            std::string moved = "(i8x16.shuffle";
            for (int32_t index : indices) moved += " " + str((long long)index);
            moved += " " + vector + " " + vector + ")";
            vector = temp("(" + shape.name + ".add " + vector + " " + moved + ")", sets);
        }
        return "(block (result " + shape.scalar + ") " + sets + extract(shape, 0, vector) + ")";
    }
    if (op == Intrinsics::SIMD_MIN || op == Intrinsics::SIMD_MAX) {
        // `self` unless `rhs` is smaller (larger); a NaN on either side keeps `self`.
        bool min = op == Intrinsics::SIMD_MIN;
        if (shape.real) return "(" + shape.name + (min ? ".pmin " : ".pmax ") + argument(0) + " " + argument(1) + ")";
        if (shape.bytes < 8) return "(" + shape.name + (min ? ".min" : ".max") + (shape.isUnsigned ? "_u " : "_s ") + argument(0) + " " + argument(1) + ")";
        std::string sets;
        std::string self = temp(argument(0), sets);
        std::string other = temp(argument(1), sets);
        std::string replaces = min ? integerCompare(shape, "lt", other, self) : integerCompare(shape, "lt", self, other);
        return "(block (result v128) " + sets + "(v128.bitselect " + other + " " + self + " " + replaces + "))";
    }
    if (op == Intrinsics::SIMD_ABS) {
        if (shape.isUnsigned) return argument(0);
        return "(" + shape.name + ".abs " + argument(0) + ")";
    }
    if (op == Intrinsics::SIMD_SQRT) return "(" + shape.name + ".sqrt " + argument(0) + ")";
    if (op == Intrinsics::SIMD_FLOOR) return "(" + shape.name + ".floor " + argument(0) + ")";
    if (op == Intrinsics::SIMD_CEIL) return "(" + shape.name + ".ceil " + argument(0) + ")";
    if (op == Intrinsics::SIMD_TRUNC) return "(" + shape.name + ".trunc " + argument(0) + ")";
    static const std::pair<const char*, const char*> comparisons[] = {{Intrinsics::SIMD_EQ, "eq"}, {Intrinsics::SIMD_NE, "ne"},
                                                                      {Intrinsics::SIMD_LT, "lt"}, {Intrinsics::SIMD_LE, "le"},
                                                                      {Intrinsics::SIMD_GT, "gt"}, {Intrinsics::SIMD_GE, "ge"}};
    for (const auto& [intrinsic, predicate] : comparisons) {
        if (op == intrinsic) return compare(shape, predicate, argument(0), argument(1));
    }
    if (op == Intrinsics::SIMD_SELECT) {
        Shape mask = shapeOf(types.at(0));
        std::string set = "(" + mask.integer + ".ne " + argument(0) + " (v128.const i64x2 0 0))";
        return "(v128.bitselect " + argument(1) + " " + argument(2) + " " + set + ")";
    }
    if (op == Intrinsics::SIMD_ANY) return "(v128.any_true " + argument(0) + ")";
    if (op == Intrinsics::SIMD_ALL) return "(" + shape.integer + ".all_true " + argument(0) + ")";
    if (op == Intrinsics::SIMD_TEXT) {
        // "[a, b, …]", each lane written as "${lane}" writes it; each partial text is freed once joined on.
        std::string sets;
        std::string vector = temp(argument(0), sets);
        auto constant = [&](const std::string& text) { return TextPiece{"(i32.const " + str(internString(text)) + ")"}; };
        TextPiece text = constant("[");
        for (int32_t i = 0; i < shape.lanes; i++) {
            if (i > 0) text = joinText(text, constant(", "));
            text = joinText(text, textOfValue(extract(shape, i, vector), shape.lane));
        }
        text = joinText(text, constant("]"));
        return "(block (result i32) " + sets + text.text + ")";
    }
    fail("WebAssembly has no vector operation " + op);
}

}  // namespace azora
