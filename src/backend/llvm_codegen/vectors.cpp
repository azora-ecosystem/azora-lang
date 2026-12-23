// LlvmCodegen: the SIMD vectors of std.simd as LLVM vectors.
//
// A `Float4` is a `<4 x float>` value: its arithmetic is one vector
// instruction, and the `__simd_*` operations (ir_generator/vectors.cpp) are
// shuffles, lane inserts and extracts and LLVM's vector intrinsics, which the
// code generator turns into the processor's SIMD instructions (SSE/AVX, NEON)
// or splits into narrower ones where it has none that wide.
//
// Every lane computes what the interpreter computes: a sum adds halves first,
// a minimum keeps `self` unless `rhs` is smaller, a real lane converted to an
// integer saturates. A vector in memory is only as aligned as its place - an
// array's elements follow its 8-byte length - so vector loads and stores state
// their alignment (see emit()).
#include "backend/llvm_codegen.h"

#include "base/failure.h"
#include "base/text.h"
#include "ir/mangling.h"

namespace azora {

namespace {

/** `<0, 1, …>`: lanes [from] ..< [from] + [count] as a shuffle mask. */
std::string laneMask(int32_t from, int32_t count) {
    std::string mask = "<";
    for (int32_t i = 0; i < count; i++) {
        if (i > 0) mask += ", ";
        mask += "i32 " + str((long long)(from + i));
    }
    return mask + ">";
}

}  // namespace

/** LLVM's name for a vector type in an intrinsic's name: `v4f32`, `v16i8`. */
std::string LlvmCodegen::vectorSuffix(const IrType& vector) {
    const IrTypeVector& shape = irCast<IrTypeVector>(vector);
    std::string lane = irIs<IrTypeFloat>(shape.element)    ? "f32"
                       : irIs<IrTypeDouble>(shape.element) ? "f64"
                                                           : "i" + str((long long)integerBitWidth(shape.element));
    return "v" + str((long long)shape.lanes) + lane;
}

/** `<N x i1>` for [vector]'s lanes. */
std::string LlvmCodegen::vectorBits(const IrType& vector) { return "<" + str((long long)irCast<IrTypeVector>(vector).lanes) + " x i1>"; }

/** Calls the LLVM intrinsic [name], declaring it once. */
std::string LlvmCodegen::callIntrinsic(const std::string& result, const std::string& name, const std::vector<std::string>& args,
                                       const std::vector<std::string>& types) {
    std::string params;
    std::string values;
    for (size_t i = 0; i < args.size(); i++) {
        if (i > 0) {
            params += ", ";
            values += ", ";
        }
        params += types[i];
        values += types[i] + " " + args[i];
    }
    intrinsicDeclarations.add("declare " + result + " @" + name + "(" + params + ")");
    std::string tmp = nextTmp();
    emit("  " + tmp + " = call " + result + " @" + name + "(" + values + ")");
    return tmp;
}

/** A vector of [vector]'s type with [lane] (a value of its lane type) in every lane. */
std::string LlvmCodegen::emitVectorSplat(const std::string& lane, const IrType& vector) {
    std::string vt = mapType(vector);
    std::string et = mapType(irCast<IrTypeVector>(vector).element);
    std::string first = nextTmp();
    emit("  " + first + " = insertelement " + vt + " undef, " + et + " " + lane + ", i32 0");
    std::string splat = nextTmp();
    emit("  " + splat + " = shufflevector " + vt + " " + first + ", " + vt + " undef, <" + str((long long)irCast<IrTypeVector>(vector).lanes) +
         " x i32> zeroinitializer");
    return splat;
}

/** Stops the program unless lane [index] (an i64) is one of [lanes]. */
void LlvmCodegen::emitLaneCheck(const std::string& index, int32_t lanes) {
    std::string valid = nextTmp();
    emit("  " + valid + " = icmp ult i64 " + index + ", " + str((long long)lanes));
    std::string ok = nextLabel("lane_ok");
    std::string bad = nextLabel("lane_fail");
    emitTerminator("  br i1 " + valid + ", label %" + ok + ", label %" + bad);
    startBlock(bad);
    usesIndexFail = true;
    emit("  call void @__azora_index_fail(i64 " + index + ", i64 " + str((long long)lanes) + ")");
    emitTerminator("  unreachable");
    startBlock(ok);
}

/**
 * Stops the program unless elements [at] ..< [at] + [count] are in the array
 * [raw]; the failure names the first one that is not. Answers a pointer to
 * element [at] as a pointer to [vectorType].
 */
std::string LlvmCodegen::emitVectorSpan(const std::string& raw, const std::string& at, int32_t count, const IrType& element,
                                        const std::string& vectorType) {
    std::string length = emitArrayLengthI64(raw);
    std::string limit = nextTmp();
    emit("  " + limit + " = sub i64 " + length + ", " + str((long long)count));
    std::string negative = nextTmp();
    emit("  " + negative + " = icmp slt i64 " + at + ", 0");
    std::string past = nextTmp();
    emit("  " + past + " = icmp sgt i64 " + at + ", " + limit);
    std::string outside = nextTmp();
    emit("  " + outside + " = or i1 " + negative + ", " + past);
    std::string ok = nextLabel("span_ok");
    std::string bad = nextLabel("span_fail");
    emitTerminator("  br i1 " + outside + ", label %" + bad + ", label %" + ok);
    startBlock(bad);
    // [at] itself when it is before the array or past its end, else the array's length.
    std::string beyond = nextTmp();
    emit("  " + beyond + " = icmp sgt i64 " + at + ", " + length);
    std::string keepAt = nextTmp();
    emit("  " + keepAt + " = or i1 " + negative + ", " + beyond);
    std::string first = nextTmp();
    emit("  " + first + " = select i1 " + keepAt + ", i64 " + at + ", i64 " + length);
    usesIndexFail = true;
    emit("  call void @__azora_index_fail(i64 " + first + ", i64 " + length + ")");
    emitTerminator("  unreachable");
    startBlock(ok);
    std::string et = mapType(element);
    std::string dataRaw = nextTmp();
    emit("  " + dataRaw + " = getelementptr i8, i8* " + raw + ", i64 8");
    std::string data = nextTmp();
    emit("  " + data + " = bitcast i8* " + dataRaw + " to " + et + "*");
    std::string elementPointer = nextTmp();
    emit("  " + elementPointer + " = getelementptr " + et + ", " + et + "* " + data + ", i64 " + at);
    std::string pointer = nextTmp();
    emit("  " + pointer + " = bitcast " + et + "* " + elementPointer + " to " + vectorType + "*");
    return pointer;
}

/** The lanes of [left] and [right] compared with [predicate] (`lt`, `eq`, …), as `<N x i1>`. */
std::string LlvmCodegen::emitLaneCompare(const std::string& predicate, const std::string& left, const std::string& right, const IrType& vector) {
    const IrType& lane = irCast<IrTypeVector>(vector).element;
    std::string inst;
    if (IrTypes::isFloat(lane)) {
        // Ordered, so a NaN compares false - except `ne`, which it satisfies, as IEEE 754 says.
        inst = predicate == "ne" ? "fcmp une" : "fcmp o" + predicate;
    } else if (predicate == "eq" || predicate == "ne") {
        inst = "icmp " + predicate;
    } else {
        inst = std::string("icmp ") + (isUnsigned(lane) ? "u" : "s") + predicate;
    }
    std::string tmp = nextTmp();
    emit("  " + tmp + " = " + inst + " " + mapType(vector) + " " + left + ", " + right);
    return tmp;
}

std::string LlvmCodegen::emitVectorBinary(const IrExprBinary& expr) {
    IrType type = typeOf(expr.left);
    const IrTypeVector& shape = irCast<IrTypeVector>(type);
    std::string vt = mapType(type);
    std::string left = emitExpr(expr.left);
    std::string right = emitExpr(expr.right);
    bool real = IrTypes::isFloat(shape.element);
    bool u = isUnsigned(shape.element);
    if (expr.op == IrBinaryOp::EQ || expr.op == IrBinaryOp::NEQ) {
        std::string equal = emitLaneCompare("eq", left, right, type);
        std::string all = callIntrinsic("i1", "llvm.vector.reduce.and.v" + str((long long)shape.lanes) + "i1", {equal}, {vectorBits(type)});
        if (expr.op == IrBinaryOp::EQ) return all;
        std::string tmp = nextTmp();
        emit("  " + tmp + " = xor i1 " + all + ", true");
        return tmp;
    }
    if (isShift(expr.op)) {
        // Any lane's count outside the lane's width panics; unsigned, a negative count is one.
        std::string width = nextTmp();
        std::string bits = emitVectorSplat(str((long long)integerBitWidth(shape.element)), type);
        emit("  " + width + " = icmp uge " + vt + " " + right + ", " + bits);
        std::string invalid = callIntrinsic("i1", "llvm.vector.reduce.or.v" + str((long long)shape.lanes) + "i1", {width}, {vectorBits(type)});
        emitArithmeticFailure(invalid, "panic: integer shift count is outside the operand width");
    }
    std::string inst;
    switch (expr.op) {
    case IrBinaryOp::ADD: inst = real ? "fadd" : "add"; break;
    case IrBinaryOp::SUB: inst = real ? "fsub" : "sub"; break;
    case IrBinaryOp::MUL: inst = real ? "fmul" : "mul"; break;
    case IrBinaryOp::DIV:
        if (!real) fail("integer lanes have no vector division");
        inst = "fdiv";
        break;
    case IrBinaryOp::BIT_AND: inst = "and"; break;
    case IrBinaryOp::BIT_OR: inst = "or"; break;
    case IrBinaryOp::BIT_XOR: inst = "xor"; break;
    case IrBinaryOp::SHL: inst = "shl"; break;
    case IrBinaryOp::SHR: inst = u ? "lshr" : "ashr"; break;
    case IrBinaryOp::USHR: inst = "lshr"; break;
    default: fail(std::string("LLVM cannot apply ") + name(expr.op) + " to " + shape.name);
    }
    std::string tmp = nextTmp();
    emit("  " + tmp + " = " + inst + " " + vt + " " + left + ", " + right);
    return tmp;
}

std::string LlvmCodegen::emitVectorUnary(const IrExprUnary& expr) {
    IrType type = typeOf(expr.operand);
    std::string vt = mapType(type);
    std::string operand = emitExpr(expr.operand);
    std::string tmp = nextTmp();
    if (expr.op == IrUnaryOp::BIT_NOT) {
        emit("  " + tmp + " = xor " + vt + " " + operand + ", " + emitVectorSplat("-1", type));
    } else if (IrTypes::isFloat(irCast<IrTypeVector>(type).element)) {
        emit("  " + tmp + " = fneg " + vt + " " + operand);
    } else {
        emit("  " + tmp + " = sub " + vt + " zeroinitializer, " + operand);
    }
    return tmp;
}

std::string LlvmCodegen::emitVectorCast(const std::string& value, const IrType& from, const IrType& to) {
    const IrType& source = irCast<IrTypeVector>(from).element;
    const IrType& target = irCast<IrTypeVector>(to).element;
    std::string ft = mapType(from);
    std::string tt = mapType(to);
    bool fromReal = IrTypes::isFloat(source);
    bool toReal = IrTypes::isFloat(target);
    std::string inst;
    if (fromReal && !toReal) {
        // Saturating, NaN to zero: what the interpreter and WebAssembly's trunc_sat compute.
        std::string sat = isUnsigned(target) ? "llvm.fptoui.sat." : "llvm.fptosi.sat.";
        return callIntrinsic(tt, sat + vectorSuffix(to) + "." + vectorSuffix(from), {value}, {ft});
    }
    if (!fromReal && toReal) {
        inst = isUnsigned(source) ? "uitofp" : "sitofp";
    } else if (fromReal) {
        int32_t fw = irIs<IrTypeFloat>(source) ? 32 : 64;
        int32_t tw = irIs<IrTypeFloat>(target) ? 32 : 64;
        if (fw == tw) return value;
        inst = fw < tw ? "fpext" : "fptrunc";
    } else {
        int32_t fw = integerBitWidth(source);
        int32_t tw = integerBitWidth(target);
        if (fw == tw) return value;
        inst = fw > tw ? "trunc" : isUnsigned(source) ? "zext" : "sext";
    }
    std::string tmp = nextTmp();
    emit("  " + tmp + " = " + inst + " " + ft + " " + value + " to " + tt);
    return tmp;
}

/** `value as* T` between numbers or vectors of one size: the same bits, read as the other type. */
std::string LlvmCodegen::emitBitCast(const IrExprCall& expr) {
    if (expr.args.size() != 1) fail(std::string(Intrinsics::BIT_CAST) + " takes one argument");
    std::string value = emitExpr(expr.args[0]);
    std::string from = mapType(typeOf(expr.args[0]));
    std::string to = mapType(expr.type);
    if (from == to) return value;
    std::string tmp = nextTmp();
    emit("  " + tmp + " = bitcast " + from + " " + value + " to " + to);
    return tmp;
}

std::string LlvmCodegen::emitVectorCall(const IrExprCall& expr) {
    const std::string& op = expr.name;
    std::vector<std::string> args;
    std::vector<IrType> types;
    for (const IrExpr& argument : expr.args) {
        args.push_back(emitExpr(argument));
        types.push_back(typeOf(argument));
    }
    auto argument = [&](size_t i) -> const std::string& {
        if (i >= args.size()) fail(op + " takes more arguments");
        return args[i];
    };
    // The vector the operation works on: its first argument's, the values' for a select, or the one it makes.
    IrType type = op == Intrinsics::SIMD_SELECT ? types.at(1) : !types.empty() && irIs<IrTypeVector>(types[0]) ? types[0] : expr.type;
    const IrTypeVector& shape = irCast<IrTypeVector>(type);
    std::string vt = mapType(type);
    std::string et = mapType(shape.element);
    bool real = IrTypes::isFloat(shape.element);
    auto lane = [&](size_t i) { return coerceNumeric(argument(i), types[i], shape.element); };
    auto index = [&](size_t i) { return indexToI64(argument(i), types[i]); };

    if (op == Intrinsics::SIMD_SPLAT) return emitVectorSplat(lane(0), type);
    if (op == Intrinsics::SIMD_MAKE) {
        std::string vector = "undef";
        for (size_t i = 0; i < args.size(); i++) {
            std::string next = nextTmp();
            emit("  " + next + " = insertelement " + vt + " " + vector + ", " + et + " " + lane(i) + ", i32 " + str((long long)i));
            vector = next;
        }
        return vector;
    }
    if (op == Intrinsics::SIMD_LOAD) {
        std::string pointer = emitVectorSpan(argument(0), index(1), shape.lanes, shape.element, vt);
        std::string tmp = nextTmp();
        emit("  " + tmp + " = load " + vt + ", " + vt + "* " + pointer + ", align " + str((long long)sizeOfScalar(shape.element)));
        return tmp;
    }
    if (op == Intrinsics::SIMD_STORE) {
        std::string pointer = emitVectorSpan(argument(1), index(2), shape.lanes, shape.element, vt);
        emit("  store " + vt + " " + argument(0) + ", " + vt + "* " + pointer + ", align " + str((long long)sizeOfScalar(shape.element)));
        return "0";
    }
    if (op == Intrinsics::SIMD_LANE || op == Intrinsics::SIMD_WITH) {
        // A lane written as a number was checked when the program was; any other is checked here.
        const IrExprIntLiteral* literal = as<IrExprIntLiteral>(expr.args.at(1));
        std::string at = literal ? str((long long)literal->value) : index(1);
        if (!literal) emitLaneCheck(at, shape.lanes);
        std::string tmp = nextTmp();
        if (op == Intrinsics::SIMD_LANE) {
            emit("  " + tmp + " = extractelement " + vt + " " + argument(0) + ", i64 " + at);
        } else {
            emit("  " + tmp + " = insertelement " + vt + " " + argument(0) + ", " + et + " " + lane(2) + ", i64 " + at);
        }
        return tmp;
    }
    if (op == Intrinsics::SIMD_SUM) {
        // Halves first: the upper half added to the lower one until one lane is left, in this order on every target.
        std::string vector = argument(0);
        std::string current = vt;
        for (int32_t n = shape.lanes; n > 1; n /= 2) {
            std::string half = "<" + str((long long)(n / 2)) + " x " + et + ">";
            std::string low = nextTmp();
            emit("  " + low + " = shufflevector " + current + " " + vector + ", " + current + " undef, <" + str((long long)(n / 2)) + " x i32> " +
                 laneMask(0, n / 2));
            std::string high = nextTmp();
            emit("  " + high + " = shufflevector " + current + " " + vector + ", " + current + " undef, <" + str((long long)(n / 2)) + " x i32> " +
                 laneMask(n / 2, n / 2));
            std::string sum = nextTmp();
            emit("  " + sum + " = " + (real ? "fadd " : "add ") + half + " " + low + ", " + high);
            vector = sum;
            current = half;
        }
        std::string tmp = nextTmp();
        emit("  " + tmp + " = extractelement " + current + " " + vector + ", i32 0");
        return tmp;
    }
    if (op == Intrinsics::SIMD_MIN || op == Intrinsics::SIMD_MAX) {
        // `self` unless `rhs` is smaller (larger); a NaN on either side keeps `self`.
        bool min = op == Intrinsics::SIMD_MIN;
        std::string other = min ? emitLaneCompare("lt", argument(1), argument(0), type) : emitLaneCompare("lt", argument(0), argument(1), type);
        std::string tmp = nextTmp();
        emit("  " + tmp + " = select " + vectorBits(type) + " " + other + ", " + vt + " " + argument(1) + ", " + vt + " " + argument(0));
        return tmp;
    }
    if (op == Intrinsics::SIMD_ABS) {
        if (real) return callIntrinsic(vt, "llvm.fabs." + vectorSuffix(type), {argument(0)}, {vt});
        if (isUnsigned(shape.element)) return argument(0);
        // The most negative lane stays itself, as `-x` wraps it.
        return callIntrinsic(vt, "llvm.abs." + vectorSuffix(type), {argument(0), "false"}, {vt, "i1"});
    }
    if (op == Intrinsics::SIMD_SQRT) return callIntrinsic(vt, "llvm.sqrt." + vectorSuffix(type), {argument(0)}, {vt});
    if (op == Intrinsics::SIMD_FLOOR) return callIntrinsic(vt, "llvm.floor." + vectorSuffix(type), {argument(0)}, {vt});
    if (op == Intrinsics::SIMD_CEIL) return callIntrinsic(vt, "llvm.ceil." + vectorSuffix(type), {argument(0)}, {vt});
    if (op == Intrinsics::SIMD_TRUNC) return callIntrinsic(vt, "llvm.trunc." + vectorSuffix(type), {argument(0)}, {vt});
    static const std::pair<const char*, const char*> comparisons[] = {{Intrinsics::SIMD_EQ, "eq"}, {Intrinsics::SIMD_NE, "ne"},
                                                                      {Intrinsics::SIMD_LT, "lt"}, {Intrinsics::SIMD_LE, "le"},
                                                                      {Intrinsics::SIMD_GT, "gt"}, {Intrinsics::SIMD_GE, "ge"}};
    for (const auto& [intrinsic, predicate] : comparisons) {
        if (op != intrinsic) continue;
        std::string bits = emitLaneCompare(predicate, argument(0), argument(1), type);
        std::string tmp = nextTmp();
        emit("  " + tmp + " = sext " + vectorBits(type) + " " + bits + " to " + mapType(expr.type));
        return tmp;
    }
    if (op == Intrinsics::SIMD_SELECT) {
        std::string mt = mapType(types.at(0));
        std::string set = nextTmp();
        emit("  " + set + " = icmp ne " + mt + " " + argument(0) + ", zeroinitializer");
        std::string tmp = nextTmp();
        emit("  " + tmp + " = select " + vectorBits(type) + " " + set + ", " + vt + " " + argument(1) + ", " + vt + " " + argument(2));
        return tmp;
    }
    if (op == Intrinsics::SIMD_ANY || op == Intrinsics::SIMD_ALL) {
        std::string set = nextTmp();
        emit("  " + set + " = icmp ne " + vt + " " + argument(0) + ", zeroinitializer");
        std::string reduce = op == Intrinsics::SIMD_ANY ? "or" : "and";
        return callIntrinsic("i1", "llvm.vector.reduce." + reduce + ".v" + str((long long)shape.lanes) + "i1", {set}, {vectorBits(type)});
    }
    if (op == Intrinsics::SIMD_TEXT) {
        // "[a, b, …]", each lane written as "${lane}" writes it; each partial text is freed once joined on.
        usesStrConcat = true;
        TextPiece text{gepString(addStringConstant("[")), ""};
        auto join = [&](const TextPiece& piece) {
            std::string joined = nextTmp();
            emit("  " + joined + " = call i8* @__azora_str_concat(i8* " + text.text + ", i8* " + piece.text + ")");
            freeBuilt(text.built);
            freeBuilt(piece.built);
            text = TextPiece{joined, joined};
        };
        for (int32_t i = 0; i < shape.lanes; i++) {
            std::string value = nextTmp();
            emit("  " + value + " = extractelement " + vt + " " + argument(0) + ", i32 " + str((long long)i));
            TextPiece piece = textOfValue(value, shape.element);
            if (i > 0) join(TextPiece{gepString(addStringConstant(", ")), ""});
            join(piece);
        }
        join(TextPiece{gepString(addStringConstant("]")), ""});
        return text.text;
    }
    fail("LLVM has no vector operation " + op);
}

}  // namespace azora
