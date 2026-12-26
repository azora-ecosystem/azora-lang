// LlvmCodegen: arithmetic, comparisons and conversions of real numbers. Those of a Quad are the runtime's own functions (see
// quad_runtime.h): LLVM would call ones that not every system comes with.
#include "backend/llvm_codegen.h"

#include "backend/quad_runtime.h"
#include "base/failure.h"

namespace azora {

/** Calls the Quad function [name] with [args], each written with its type. */
std::string LlvmCodegen::callQuad(const std::string& result, const std::string& name, const std::string& args) {
    usesQuad = true;
    std::string tmp = nextTmp();
    emit("  " + tmp + " = call " + result + " @__azora_quad_" + name + "(" + args + ")");
    return tmp;
}

/** [left] and [right], real numbers of [type], under the arithmetic [op]. */
std::string LlvmCodegen::emitRealArithmetic(IrBinaryOp op, const IrType& type, const std::string& left, const std::string& right) {
    const char* inst = op == IrBinaryOp::ADD   ? "add"
                       : op == IrBinaryOp::SUB ? "sub"
                       : op == IrBinaryOp::MUL ? "mul"
                       : op == IrBinaryOp::DIV ? "div"
                       : op == IrBinaryOp::MOD ? "rem"
                                               : nullptr;
    if (!inst) fail(std::string("Unsupported float op: ") + name(op));
    if (irIs<IrTypeQuad>(type)) return callQuad("fp128", inst, "fp128 " + left + ", fp128 " + right);
    std::string tmp = nextTmp();
    emit("  " + tmp + " = f" + inst + " " + mapType(type) + " " + left + ", " + right);
    return tmp;
}

/**
 * The `i1` of comparing [left] with [right], real numbers of [type]. As IEEE has it, nothing is equal to NaN, before it or after
 * it, and `!=` holds of it.
 */
std::string LlvmCodegen::emitRealComparison(IrBinaryOp op, const IrType& type, const std::string& left, const std::string& right) {
    struct Comparison {
        const char* real;
        /** Of a Quad's order: -1, 0 or 1, or 2 when a side is NaN. */
        const char* order;
    };
    auto of = [&]() -> Comparison {
        switch (op) {
        case IrBinaryOp::EQ: return {"oeq", "eq i32 %, 0"};
        case IrBinaryOp::NEQ: return {"une", "ne i32 %, 0"};
        case IrBinaryOp::LT: return {"olt", "eq i32 %, -1"};
        case IrBinaryOp::LTE: return {"ole", "sle i32 %, 0"};
        case IrBinaryOp::GT: return {"ogt", "eq i32 %, 1"};
        // -1 is the largest there is without a sign.
        case IrBinaryOp::GTE: return {"oge", "ult i32 %, 2"};
        default: fail(std::string("Unsupported float op: ") + name(op));
        }
    };
    Comparison comparison = of();
    if (irIs<IrTypeQuad>(type)) {
        std::string test = comparison.order;
        test.replace(test.find('%'), 1, callQuad("i32", "order", "fp128 " + left + ", fp128 " + right));
        std::string tmp = nextTmp();
        emit("  " + tmp + " = icmp " + test);
        return tmp;
    }
    std::string tmp = nextTmp();
    emit("  " + tmp + " = fcmp " + comparison.real + " " + mapType(type) + " " + left + ", " + right);
    return tmp;
}

/** `-`[operand], a real number of [type]. */
std::string LlvmCodegen::emitRealNegation(const IrType& type, const std::string& operand) {
    if (!irIs<IrTypeQuad>(type)) {
        std::string tmp = nextTmp();
        emit("  " + tmp + " = fneg " + mapType(type) + " " + operand);
        return tmp;
    }
    std::string bits = nextTmp();
    emit("  " + bits + " = bitcast fp128 " + operand + " to i128");
    std::string turned = nextTmp();
    emit("  " + turned + " = xor i128 " + bits + ", -170141183460469231731687303715884105728");
    std::string tmp = nextTmp();
    emit("  " + tmp + " = bitcast i128 " + turned + " to fp128");
    return tmp;
}

/** [value] of the integer or real type [from] as a Quad. */
std::string LlvmCodegen::convertToQuad(const std::string& value, const IrType& from) {
    std::string type = mapType(from);
    if (IrTypes::isFloat(from)) {
        std::string wide = value;
        if (type != "double") {
            // A Double holds every Half and Float.
            wide = nextTmp();
            emit("  " + wide + " = fpext " + type + " " + value + " to double");
        }
        return callQuad("fp128", "from_double", "double " + wide);
    }
    std::string wide = value;
    if (type != "i128") {
        wide = nextTmp();
        emit("  " + wide + " = " + (isUnsigned(from) ? "zext " : "sext ") + type + " " + value + " to i128");
    }
    return callQuad("fp128", isUnsigned(from) ? "from_unsigned" : "from_signed", "i128 " + wide);
}

/** The Quad [value] as [to]: the real number nearest it, or its whole part held to the integer's range, NaN being 0. */
std::string LlvmCodegen::convertFromQuad(const std::string& value, const IrType& to) {
    std::string type = mapType(to);
    if (IrTypes::isFloat(to)) {
        const char* format = irIs<IrTypeHalf>(to) ? "10, i32 5" : irIs<IrTypeFloat>(to) ? "23, i32 8" : "52, i32 11";
        std::string bits = callQuad("i64", "to_real", "fp128 " + value + ", i32 " + format);
        if (!irIs<IrTypeDouble>(to)) {
            std::string narrow = nextTmp();
            emit("  " + narrow + " = trunc i64 " + bits + " to " + (irIs<IrTypeHalf>(to) ? "i16" : "i32"));
            bits = narrow;
        }
        std::string tmp = nextTmp();
        emit("  " + tmp + " = bitcast " + (irIs<IrTypeHalf>(to) ? "i16 " : irIs<IrTypeFloat>(to) ? "i32 " : "i64 ") + bits + " to " + type);
        return tmp;
    }
    std::string wide =
        callQuad("i128", isUnsigned(to) ? "to_unsigned" : "to_signed", "fp128 " + value + ", i32 " + std::to_string(integerBitWidth(to)));
    if (type == "i128") return wide;
    std::string tmp = nextTmp();
    emit("  " + tmp + " = trunc i128 " + wide + " to " + type);
    return tmp;
}

}  // namespace azora
