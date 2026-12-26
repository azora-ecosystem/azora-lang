// LlvmCodegen: unary and binary operators, nullable equality,
// if-expressions, foreign strings, `inject`, arithmetic failures, short
// circuits, string operators and string templates.
#include "backend/llvm_codegen.h"

#include "base/failure.h"
#include "base/text.h"
#include "ir/mangling.h"

namespace azora {

std::string LlvmCodegen::emitUnary(const IrExprUnary& expr) {
    if (irIs<IrTypeVector>(expr.type)) return emitVectorUnary(expr);
    std::string operand = emitExpr(expr.operand);
    std::string tmp = nextTmp();
    switch (expr.op) {
    case IrUnaryOp::NEG: {
        std::string llvmType = mapType(expr.type);
        if (IrTypes::isInteger(expr.type)) {
            emit("  " + tmp + " = sub " + llvmType + " 0, " + operand);
        } else if (IrTypes::isFloat(expr.type)) {
            emit("  " + tmp + " = fneg " + llvmType + " " + operand);
        } else {
            fail("LLVM cannot negate an erased " + shown(expr.type) + " yet");
        }
        break;
    }
    case IrUnaryOp::NOT: emit("  " + tmp + " = xor i1 " + operand + ", 1"); break;
    case IrUnaryOp::BIT_NOT: emit("  " + tmp + " = xor " + mapType(expr.type) + " " + operand + ", -1"); break;
    }
    return tmp;
}

std::string LlvmCodegen::emitIncDec(const IrExprIncDec& expr) {
    IrType exprType = expr.target->type;
    std::string type = mapType(exprType);
    LocalVar slot{"@" + expr.target->name, type};
    if (const LocalVar* local = localVar(expr.target->name)) slot = *local;
    std::string old = nextTmp();
    emit("  " + old + " = load " + slot.type + ", " + slot.type + "* " + slot.address);
    bool isFloat = IrTypes::isFloat(exprType);
    std::string amount = isFloat ? floatConst(1.0, exprType, std::nullopt) : "1";
    std::string updated = nextTmp();
    std::string op = isFloat ? (expr.delta > 0 ? "fadd" : "fsub") : (expr.delta > 0 ? "add" : "sub");
    emit("  " + updated + " = " + op + " " + type + " " + old + ", " + amount);
    emit("  store " + type + " " + updated + ", " + type + "* " + slot.address);
    return expr.prefix ? updated : old;
}

/** The `i1` of the flagged nullable [value] holding nothing. */
std::string LlvmCodegen::emitAbsent(const std::string& value, const IrTypeNullable& type) {
    std::string present = presentFlag(value, type);
    std::string absent = nextTmp();
    emit("  " + absent + " = xor i1 " + present + ", true");
    return absent;
}

/** [value] as a side of a flagged equality. A plain value is always present. */
LlvmCodegen::EqualitySide LlvmCodegen::equalitySide(const std::string& value, const IrType& type) {
    if (!isFlagged(type)) return EqualitySide{"true", value, type};
    const IrTypeNullable& nullable = irCast<IrTypeNullable>(type);
    std::string present = presentFlag(value, nullable);
    std::string held = heldValue(value, nullable);
    return EqualitySide{present, held, nullableInner(nullable)};
}

/** The `i1` of two sides being equal: neither holds a value, or both hold equal ones. */
std::string LlvmCodegen::emitSidesEqual(const EqualitySide& left, const EqualitySide& right) {
    std::string same = nextTmp();
    if (isNumericLike(left.type) && isNumericLike(right.type)) {
        IrType common = commonNumeric(left.type, right.type);
        std::string a = coerceNumeric(left.value, left.type, common);
        std::string b = coerceNumeric(right.value, right.type, common);
        std::string compare = IrTypes::isFloat(common) ? "fcmp oeq" : "icmp eq";
        emit("  " + same + " = " + compare + " " + mapType(common) + " " + a + ", " + b);
    } else if (irIs<IrTypeBool>(left.type) && irIs<IrTypeBool>(right.type)) {
        emit("  " + same + " = icmp eq i1 " + left.value + ", " + right.value);
    } else {
        // An erased value compares by its bits, as erased `==` does.
        std::string a = erasedBits(left.value, left.type);
        std::string b = erasedBits(right.value, right.type);
        emit("  " + same + " = icmp eq i8* " + a + ", " + b);
    }
    std::string both = nextTmp();
    emit("  " + both + " = and i1 " + left.present + ", " + right.present);
    std::string held = nextTmp();
    emit("  " + held + " = and i1 " + both + ", " + same);
    std::string either = nextTmp();
    emit("  " + either + " = or i1 " + left.present + ", " + right.present);
    std::string neither = nextTmp();
    emit("  " + neither + " = xor i1 " + either + ", true");
    std::string equal = nextTmp();
    emit("  " + equal + " = or i1 " + held + ", " + neither);
    return equal;
}

/** `==` or `!=` with a flagged nullable on a side. */
std::string LlvmCodegen::emitFlaggedEquality(const IrExprBinary& expr) {
    std::string equal;
    if (isNullLiteral(expr.left) || isNullLiteral(expr.right)) {
        const IrExpr& side = isNullLiteral(expr.right) ? expr.left : expr.right;
        std::string value = emitExpr(side);
        IrType sideType = typeOf(side);
        equal = emitAbsent(value, irCast<IrTypeNullable>(sideType));
    } else {
        std::string leftValue = emitExpr(expr.left);
        EqualitySide left = equalitySide(leftValue, typeOf(expr.left));
        std::string rightValue = emitExpr(expr.right);
        EqualitySide right = equalitySide(rightValue, typeOf(expr.right));
        equal = emitSidesEqual(left, right);
    }
    if (expr.op == IrBinaryOp::EQ) return equal;
    std::string result = nextTmp();
    emit("  " + result + " = xor i1 " + equal + ", true");
    return result;
}

/** What [expr] computes, freeing the text built only to be an operand of it. */
std::string LlvmCodegen::emitBinary(const IrExprBinary& expr) {
    size_t mark = pendingTemporaries.size();
    std::string value = emitBinaryValue(expr);
    releaseTemporaries(mark);
    return value;
}

std::string LlvmCodegen::emitBinaryValue(const IrExprBinary& expr) {
    IrType leftType = typeOf(expr.left);
    IrType rightType = typeOf(expr.right);
    if (irIs<IrTypeVector>(leftType) && irIs<IrTypeVector>(rightType)) return emitVectorBinary(expr);
    // A nullable added to a String is written as interpolating it writes: `null` when it holds nothing.
    bool concatenation = expr.op == IrBinaryOp::ADD && irIs<IrTypeString>(expr.type);
    if ((isFlagged(leftType) || isFlagged(rightType)) && !concatenation) {
        if (expr.op == IrBinaryOp::EQ || expr.op == IrBinaryOp::NEQ) return emitFlaggedEquality(expr);
        // Anywhere else the checker has narrowed the operand to a value it holds.
        auto held = [&](const IrExpr& side) -> IrExpr {
            IrType type = typeOf(side);
            if (irIs<IrTypeNullable>(type) && isFlagged(type)) return make(arena, IrExprNumCast{side, nullableInner(irCast<IrTypeNullable>(type))});
            return side;
        };
        const IrType& resultType = expr.type;
        IrType computed = irIs<IrTypeNullable>(resultType) && isFlagged(resultType) ? nullableInner(irCast<IrTypeNullable>(resultType)) : resultType;
        IrExpr narrowedLeft = held(expr.left);
        IrExpr narrowedRight = held(expr.right);
        IrExprBinary* narrowed = make(arena, IrExprBinary{narrowedLeft, expr.op, narrowedRight, computed});
        std::string value = emitBinary(*narrowed);
        return coerceNumeric(value, computed, resultType);
    }
    bool equality = expr.op == IrBinaryOp::EQ || expr.op == IrBinaryOp::NEQ;
    if (equality && isNullLiteral(expr.left) != isNullLiteral(expr.right)) {
        const IrExpr& side = isNullLiteral(expr.right) ? expr.left : expr.right;
        IrType sideType = typeOf(side);
        // A value made only to be looked for goes once its address was compared.
        if (const IrExprCall* made = as<IrExprCall>(side); made && made->name == "__temporary") {
            size_t mark = pendingTemporaries.size();
            std::string value = emitExpr(side);
            std::string answer = nextTmp();
            emit("  " + answer + " = icmp " + (expr.op == IrBinaryOp::EQ ? "eq" : "ne") + " " + mapType(sideType) + " " + value + ", null");
            releaseTemporaries(mark);
            return answer;
        }
        // A constant an optional was given is read at its own type, which has no null; only an address can be one.
        if (!mayBeNull(sideType) || irIs<IrTypeString>(sideType)) {
            std::string value = emitExpr(side);
            if (!mayBeNull(sideType)) return expr.op == IrBinaryOp::EQ ? "false" : "true";
            std::string answer = nextTmp();
            emit("  " + answer + " = icmp " + (expr.op == IrBinaryOp::EQ ? "eq" : "ne") + " i8* " + value + ", null");
            return answer;
        }
    }
    // Text that may be null compares by content when both sides hold some.
    if (equality && (isNullableText(leftType) || isNullableText(rightType)) && !isNullLiteral(expr.left) && !isNullLiteral(expr.right)) {
        std::string left = emitExpr(expr.left);
        std::string right = emitExpr(expr.right);
        std::string equal = emitNullableTextEq(left, right);
        if (expr.op == IrBinaryOp::EQ) return equal;
        std::string different = nextTmp();
        emit("  " + different + " = xor i1 " + equal + ", true");
        return different;
    }
    // String-typed operations are routed to runtime helpers.
    if (irIs<IrTypeString>(leftType) || irIs<IrTypeString>(rightType)) return emitStringBinary(expr);

    // Short-circuit boolean && / || via control flow.
    if (irIs<IrTypeBool>(leftType) && (expr.op == IrBinaryOp::AND || expr.op == IrBinaryOp::OR)) return emitShortCircuit(expr);

    // Mixed numeric operands are widened to a common type first; a shift is done at the left one's.
    bool bothNumeric = isNumericLike(leftType) && isNumericLike(rightType);
    bool shift = isShift(expr.op);
    IrType opType = bothNumeric && !shift ? commonNumeric(leftType, rightType) : leftType;
    std::string llvmType = mapType(opType);

    std::string left = emitExpr(expr.left);
    if (bothNumeric) left = coerceNumeric(left, leftType, opType);
    std::string right = emitExpr(expr.right);
    // A count wider than what it shifts is checked before it is narrowed: 256 is no `Byte`'s 0.
    IrType countType = shift && bothNumeric && integerBitWidth(rightType) > integerBitWidth(opType) ? rightType : opType;
    if (bothNumeric) right = coerceNumeric(right, rightType, countType);
    bool guardedInteger = (IrTypes::isInteger(opType) || irIs<IrTypeChar>(opType)) &&
                          (expr.op == IrBinaryOp::DIV || expr.op == IrBinaryOp::MOD || shift);
    // A named result can be reserved before the guard's temporaries.
    std::string tmp = guardedInteger ? "%arithmetic." + str(labelCounter++) : nextTmp();

    if ((irIs<IrTypeNullable>(opType) || irIs<IrTypeAny>(opType) || irIs<IrTypePointer>(opType) || irIs<IrTypeNamed>(opType)) &&
        (expr.op == IrBinaryOp::EQ || expr.op == IrBinaryOp::NEQ)) {
        // Only equality against null or another pointer is meaningful.
        std::string pred = expr.op == IrBinaryOp::EQ ? "eq" : "ne";
        std::string l = left == "0" ? "null" : left;
        std::string r = right == "0" ? "null" : right;
        emit("  " + tmp + " = icmp " + pred + " i8* " + l + ", " + r);
    } else if (IrTypes::isInteger(opType) || irIs<IrTypeChar>(opType)) {
        bool u = isUnsigned(opType);
        const IrTypeInteger* integer = irAs<IrTypeInteger>(opType);
        int32_t width = integer ? integer->bits : irIs<IrTypeChar>(opType) ? 32 : 64;
        // The right operand as the instruction takes it: a divisor made safe, a count narrowed.
        std::string divisor = right;
        std::optional<std::string> overflow;
        if (expr.op == IrBinaryOp::DIV || expr.op == IrBinaryOp::MOD) {
            std::string zero = nextTmp();
            emit("  " + zero + " = icmp eq " + llvmType + " " + right + ", 0");
            emitArithmeticFailure(zero, "panic: integer division by zero");
            if (!u) {
                std::string minimum = nextTmp();
                std::string atMinimum = nextTmp();
                std::string negativeOne = nextTmp();
                std::string overflowing = nextTmp();
                std::string safeDivisor = nextTmp();
                emit("  " + minimum + " = shl " + llvmType + " 1, " + str(width - 1));
                emit("  " + atMinimum + " = icmp eq " + llvmType + " " + left + ", " + minimum);
                emit("  " + negativeOne + " = icmp eq " + llvmType + " " + right + ", -1");
                emit("  " + overflowing + " = and i1 " + atMinimum + ", " + negativeOne);
                emit("  " + safeDivisor + " = select i1 " + overflowing + ", " + llvmType + " 1, " + llvmType + " " + right);
                divisor = safeDivisor;
                overflow = overflowing;
            }
        }
        if (shift) {
            std::string invalid = nextTmp();
            // Unsigned comparison also rejects negative shift counts.
            emit("  " + invalid + " = icmp uge " + mapType(countType) + " " + right + ", " + str(width));
            emitArithmeticFailure(invalid, "panic: integer shift count is outside the operand width");
            if (!irEquals(countType, opType)) divisor = coerceNumeric(right, countType, opType);
        }
        std::string inst;
        switch (expr.op) {
        case IrBinaryOp::ADD: inst = "add " + llvmType; break;
        case IrBinaryOp::SUB: inst = "sub " + llvmType; break;
        case IrBinaryOp::MUL: inst = "mul " + llvmType; break;
        case IrBinaryOp::DIV: inst = (u ? "udiv " : "sdiv ") + llvmType; break;
        case IrBinaryOp::MOD: inst = (u ? "urem " : "srem ") + llvmType; break;
        case IrBinaryOp::EQ: inst = "icmp eq " + llvmType; break;
        case IrBinaryOp::NEQ: inst = "icmp ne " + llvmType; break;
        case IrBinaryOp::LT: inst = (u ? "icmp ult " : "icmp slt ") + llvmType; break;
        case IrBinaryOp::LTE: inst = (u ? "icmp ule " : "icmp sle ") + llvmType; break;
        case IrBinaryOp::GT: inst = (u ? "icmp ugt " : "icmp sgt ") + llvmType; break;
        case IrBinaryOp::GTE: inst = (u ? "icmp uge " : "icmp sge ") + llvmType; break;
        case IrBinaryOp::BIT_AND: inst = "and " + llvmType; break;
        case IrBinaryOp::BIT_OR: inst = "or " + llvmType; break;
        case IrBinaryOp::BIT_XOR: inst = "xor " + llvmType; break;
        case IrBinaryOp::SHL: inst = "shl " + llvmType; break;
        case IrBinaryOp::SHR: inst = (u ? "lshr " : "ashr ") + llvmType; break;
        case IrBinaryOp::USHR: inst = "lshr " + llvmType; break;
        default: fail(std::string("Unsupported int op: ") + name(expr.op));
        }
        if (overflow) {
            std::string raw = nextTmp();
            emit("  " + raw + " = " + inst + " " + left + ", " + divisor);
            emit("  " + tmp + " = select i1 " + *overflow + ", " + llvmType + " " + (expr.op == IrBinaryOp::MOD ? "0" : left) + ", " + llvmType + " " + raw);
        } else {
            emit("  " + tmp + " = " + inst + " " + left + ", " + divisor);
        }
    } else if (IrTypes::isFloat(opType)) {
        std::string inst;
        switch (expr.op) {
        case IrBinaryOp::ADD: inst = "fadd " + llvmType; break;
        case IrBinaryOp::SUB: inst = "fsub " + llvmType; break;
        case IrBinaryOp::MUL: inst = "fmul " + llvmType; break;
        case IrBinaryOp::DIV: inst = "fdiv " + llvmType; break;
        case IrBinaryOp::MOD: inst = "frem " + llvmType; break;
        case IrBinaryOp::EQ: inst = "fcmp oeq " + llvmType; break;
        // IEEE: `!=` holds when either side is NaN (unordered).
        case IrBinaryOp::NEQ: inst = "fcmp une " + llvmType; break;
        case IrBinaryOp::LT: inst = "fcmp olt " + llvmType; break;
        case IrBinaryOp::LTE: inst = "fcmp ole " + llvmType; break;
        case IrBinaryOp::GT: inst = "fcmp ogt " + llvmType; break;
        case IrBinaryOp::GTE: inst = "fcmp oge " + llvmType; break;
        default: fail(std::string("Unsupported float op: ") + name(expr.op));
        }
        emit("  " + tmp + " = " + inst + " " + left + ", " + right);
    } else if (irIs<IrTypeBool>(leftType)) {
        switch (expr.op) {
        case IrBinaryOp::EQ: emit("  " + tmp + " = icmp eq i1 " + left + ", " + right); break;
        case IrBinaryOp::NEQ: emit("  " + tmp + " = icmp ne i1 " + left + ", " + right); break;
        case IrBinaryOp::BIT_AND: emit("  " + tmp + " = and i1 " + left + ", " + right); break;
        case IrBinaryOp::BIT_OR: emit("  " + tmp + " = or i1 " + left + ", " + right); break;
        case IrBinaryOp::BIT_XOR: emit("  " + tmp + " = xor i1 " + left + ", " + right); break;
        // `false < true`: Bool is ordered as the unsigned bit it is.
        case IrBinaryOp::LT: emit("  " + tmp + " = icmp ult i1 " + left + ", " + right); break;
        case IrBinaryOp::LTE: emit("  " + tmp + " = icmp ule i1 " + left + ", " + right); break;
        case IrBinaryOp::GT: emit("  " + tmp + " = icmp ugt i1 " + left + ", " + right); break;
        case IrBinaryOp::GTE: emit("  " + tmp + " = icmp uge i1 " + left + ", " + right); break;
        default: fail(std::string("Unsupported bool op: ") + name(expr.op));
        }
    } else if (irIs<IrTypeUnit>(leftType)) {
        // Unit has one value, encoded as i8 zero.
        switch (expr.op) {
        case IrBinaryOp::EQ: emit("  " + tmp + " = icmp eq i8 " + left + ", " + right); break;
        case IrBinaryOp::NEQ: emit("  " + tmp + " = icmp ne i8 " + left + ", " + right); break;
        default: fail(std::string("Unsupported Unit op: ") + name(expr.op));
        }
    } else {
        fail(std::string("LLVM cannot apply ") + name(expr.op) + " to " + shown(leftType) + " yet (in '" + currentFunctionName + "')");
    }
    return tmp;
}

/** Lowers an if-expression to a conditional branch feeding a phi. */
std::string LlvmCodegen::emitIfExpr(const IrExprIfExpr& expr) {
    std::string cond = emitExpr(expr.condition);
    std::string thenLabel = nextLabel("ifx_then");
    std::string elseLabel = nextLabel("ifx_else");
    std::string endLabel = nextLabel("ifx_end");
    emitTerminator("  br i1 " + cond + ", label %" + thenLabel + ", label %" + elseLabel);

    std::vector<std::pair<std::string, std::string>> incoming;
    startBlock(thenLabel);
    std::string thenRaw = emitExpr(expr.thenExpr);
    std::string thenBlock = currentBlock;
    if (!terminated) {
        std::string thenValue = coerceNumeric(thenRaw, typeOf(expr.thenExpr), expr.type);
        incoming.emplace_back(thenValue, thenBlock);
        emitTerminator("  br label %" + endLabel);
    }

    startBlock(elseLabel);
    std::string elseRaw = emitExpr(expr.elseExpr);
    std::string elseBlock = currentBlock;
    if (!terminated) {
        std::string elseValue = coerceNumeric(elseRaw, typeOf(expr.elseExpr), expr.type);
        incoming.emplace_back(elseValue, elseBlock);
        emitTerminator("  br label %" + endLabel);
    }

    startBlock(endLabel);
    if (incoming.empty()) {
        emitTerminator("  unreachable");
        return defaultValue(expr.type);
    }
    std::string tmp = nextTmp();
    std::string arms;
    for (size_t i = 0; i < incoming.size(); i++) {
        if (i > 0) arms += ", ";
        arms += "[ " + incoming[i].first + ", %" + incoming[i].second + " ]";
    }
    emit("  " + tmp + " = phi " + mapType(expr.type) + " " + arms);
    return tmp;
}

/**
 * A `String` a C function returned, as Azora's own: the bytes are copied where
 * the call returns; a NULL result stops the program and names the bridge.
 */
std::string LlvmCodegen::ownForeignString(const std::string& returned, const std::string& bridge) {
    std::string isNull = nextTmp();
    emit("  " + isNull + " = icmp eq i8* " + returned + ", null");
    emitArithmeticFailure(isNull, "panic: the bridge '" + bridge + "' returned a null String");
    usesStrCopy = true;
    std::string copy = nextTmp();
    emit("  " + copy + " = call i8* @__azora_str_copy(i8* " + returned + ")");
    return copy;
}

/**
 * `inject T`: the program's one `T`, which `__singleton_T` builds for the first
 * task that asks; the others wait for it. A builder that asks for what it is
 * building would wait for itself, so that is a panic.
 */
std::string LlvmCodegen::emitInject(const IrExprCall& expr) {
    const IrExprStringLiteral* literal = expr.args.size() == 1 ? as<IrExprStringLiteral>(expr.args[0]) : nullptr;
    if (!literal) fail("LLVM inject lowering requires a type name");
    const std::string& typeName = literal->value;
    std::string factory = "__singleton_" + removePrefix(typeName, "__");
    auto found = funcReturnTypes.find(factory);
    if (found == funcReturnTypes.end()) fail("no singleton factory for '" + typeName + "' - is it declared as `solo`?");
    IrType factoryType = found->second;
    std::string type = mapType(factoryType);
    std::string name = sanitizeName(typeName);
    if (injectedSingletons.insert(name).second) {
        lazyClaimHelper();
        usesPuts = true;
        usesAbort = true;
        std::string text = addTextConstant("panic: " + injectsItself(typeName));
        std::string instance = "@__azora_singleton_" + name;
        std::string state = instance + "_state";
        std::string building = instance + "_building";
        std::string sb = instance + " = internal global " + type + " " + defaultValue(factoryType) + "\n";
        sb += state + " = internal global i8 0\n";
        sb += building + " = internal thread_local global i1 0\n\n";
        sb += "define " + type + " @__azora_inject_" + name + "() {\n";
        sb += "entry:\n";
        sb += "  %state = load atomic i8, i8* " + state + " acquire, align 1\n";
        sb += "  %made = icmp eq i8 %state, 2\n";
        sb += "  br i1 %made, label %ready, label %missing\n";
        sb += "missing:\n";
        sb += "  %again = load i1, i1* " + building + "\n";
        sb += "  br i1 %again, label %itself, label %claim\n";
        sb += "itself:\n";
        sb += "  %ignored = call i32 @puts(i8* " + text + ")\n";
        sb += "  call void @__azora_abort()\n";
        sb += "  unreachable\n";
        sb += "claim:\n";
        sb += "  %mine = call i1 @__azora_lazy_claim(i8* " + state + ")\n";
        sb += "  br i1 %mine, label %build, label %ready\n";
        sb += "build:\n";
        sb += "  store i1 1, i1* " + building + "\n";
        sb += "  %built = call " + type + " @" + factory + "()\n";
        sb += "  store i1 0, i1* " + building + "\n";
        sb += "  store " + type + " %built, " + type + "* " + instance + "\n";
        sb += "  store atomic i8 2, i8* " + state + " release, align 1\n";
        sb += "  br label %ready\n";
        sb += "ready:\n";
        sb += "  %instance = load " + type + ", " + type + "* " + instance + "\n";
        sb += "  ret " + type + " %instance\n";
        sb += "}\n";
        deferredFunctions.push_back(std::move(sb));
    }
    std::string instance = nextTmp();
    emit("  " + instance + " = call " + type + " @__azora_inject_" + name + "()");
    return coerceNumeric(instance, factoryType, expr.type);
}

void LlvmCodegen::emitArithmeticFailure(const std::string& invalid, const std::string& message) {
    usesPuts = true;
    usesAbort = true;
    std::string failure = nextLabel("arithmetic_fail");
    std::string valid = nextLabel("arithmetic_valid");
    emitTerminator("  br i1 " + invalid + ", label %" + failure + ", label %" + valid);
    startBlock(failure);
    std::string text = addTextConstant(message);
    std::string ignored = nextTmp();
    emit("  " + ignored + " = call i32 @puts(i8* " + text + ")");
    emit("  call void @__azora_abort()");
    emitTerminator("  unreachable");
    startBlock(valid);
}

/** Lowers `&&` / `||` with short-circuit evaluation via phi. */
std::string LlvmCodegen::emitShortCircuit(const IrExprBinary& expr) {
    bool isAnd = expr.op == IrBinaryOp::AND;
    std::string left = emitExpr(expr.left);
    std::string rhsLabel = nextLabel(isAnd ? "and_rhs" : "or_rhs");
    std::string endLabel = nextLabel(isAnd ? "and_end" : "or_end");
    // Capture the predecessor block that holds the left value.
    std::string leftBlock = currentBlock;
    if (isAnd) {
        emitTerminator("  br i1 " + left + ", label %" + rhsLabel + ", label %" + endLabel);
    } else {
        emitTerminator("  br i1 " + left + ", label %" + endLabel + ", label %" + rhsLabel);
    }
    startBlock(rhsLabel);
    std::string right = emitExpr(expr.right);
    std::string rhsBlock = currentBlock;
    emitTerminator("  br label %" + endLabel);
    startBlock(endLabel);
    std::string tmp = nextTmp();
    std::string shortVal = isAnd ? "false" : "true";
    emit("  " + tmp + " = phi i1 [ " + shortVal + ", %" + leftBlock + " ], [ " + right + ", %" + rhsBlock + " ]");
    return tmp;
}

/** The `i1` of two texts, either of which may be null: equal when both are null, or both hold the same text. */
std::string LlvmCodegen::emitNullableTextEq(const std::string& left, const std::string& right) {
    usesNullableStrEq = true;
    usesStrcmp = true;
    std::string equal = nextTmp();
    emit("  " + equal + " = call i1 @__azora_nullable_str_eq(i8* " + left + ", i8* " + right + ")");
    return equal;
}

std::string LlvmCodegen::emitStringBinary(const IrExprBinary& expr) {
    switch (expr.op) {
    case IrBinaryOp::ADD: return concatText(expr).text;
    case IrBinaryOp::MUL: {
        usesStrRepeat = true;
        bool leftIsString = irIs<IrTypeString>(typeOf(expr.left));
        const IrExpr& strExpr = leftIsString ? expr.left : expr.right;
        const IrExpr& intExpr = leftIsString ? expr.right : expr.left;
        std::string s = emitExpr(strExpr);
        std::string countRaw = emitExpr(intExpr);
        std::string count = coerceToI32(countRaw, typeOf(intExpr));
        std::string tmp = nextTmp();
        emit("  " + tmp + " = call i8* @__azora_str_repeat(i8* " + s + ", i32 " + count + ")");
        return tmp;
    }
    case IrBinaryOp::EQ:
    case IrBinaryOp::NEQ: {
        usesStrcmp = true;
        std::string left = emitExpr(expr.left);
        std::string right = emitExpr(expr.right);
        std::string cmp = nextTmp();
        emit("  " + cmp + " = call i32 @strcmp(i8* " + left + ", i8* " + right + ")");
        std::string tmp = nextTmp();
        std::string pred = expr.op == IrBinaryOp::EQ ? "eq" : "ne";
        emit("  " + tmp + " = icmp " + pred + " i32 " + cmp + ", 0");
        return tmp;
    }
    // Code point order: `strcmp` compares unsigned bytes, and UTF-8 keeps code point order.
    case IrBinaryOp::LT:
    case IrBinaryOp::LTE:
    case IrBinaryOp::GT:
    case IrBinaryOp::GTE: {
        usesStrcmp = true;
        std::string left = emitExpr(expr.left);
        std::string right = emitExpr(expr.right);
        std::string cmp = nextTmp();
        emit("  " + cmp + " = call i32 @strcmp(i8* " + left + ", i8* " + right + ")");
        std::string tmp = nextTmp();
        std::string pred = expr.op == IrBinaryOp::LT ? "slt" : expr.op == IrBinaryOp::LTE ? "sle" : expr.op == IrBinaryOp::GT ? "sgt" : "sge";
        emit("  " + tmp + " = icmp " + pred + " i32 " + cmp + ", 0");
        return tmp;
    }
    default:
        fail(std::string("Unsupported string op: ") + name(expr.op));
    }
}

std::string LlvmCodegen::emitStringTemplate(const IrExprStringTemplate& expr) { return templateText(expr).text; }

/** Whether [expr] joins two strings with the concat helper: the binary operations emitStringBinary's ADD writes. */
bool LlvmCodegen::concatenates(const IrExprBinary& expr) {
    if (expr.op != IrBinaryOp::ADD || !irIs<IrTypeString>(expr.type)) return false;
    IrType leftType = typeOf(expr.left);
    IrType rightType = typeOf(expr.right);
    if (irIs<IrTypeVector>(leftType) && irIs<IrTypeVector>(rightType)) return false;
    return irIs<IrTypeString>(leftType) || irIs<IrTypeString>(rightType);
}

/** `a + b` on strings: a new string; each side's text built for it is freed once joined. */
LlvmCodegen::TextPiece LlvmCodegen::concatText(const IrExprBinary& expr) {
    usesStrConcat = true;
    TextPiece left = textOf(expr.left);
    TextPiece right = textOf(expr.right);
    std::string joined = nextTmp();
    emit("  " + joined + " = call i8* @__azora_str_concat(i8* " + left.text + ", i8* " + right.text + ")");
    freeBuilt(left);
    freeBuilt(right);
    return TextPiece{joined, joined};
}

/**
 * The parts folded left to right with the concat helper. Each part's text
 * built for the template, and each partial result, is freed once joined on.
 */
LlvmCodegen::TextPiece LlvmCodegen::templateText(const IrExprStringTemplate& expr) {
    usesStrConcat = true;
    std::optional<TextPiece> acc;
    for (const IrTemplatePart& part : expr.parts) {
        TextPiece piece = part.isLiteral ? TextPiece{addTextConstant(part.text), ""} : textOf(part.expr);
        if (!acc) {
            acc = piece;
            continue;
        }
        std::string joined = nextTmp();
        emit("  " + joined + " = call i8* @__azora_str_concat(i8* " + acc->text + ", i8* " + piece.text + ")");
        freeBuilt(*acc);
        freeBuilt(piece);
        acc = TextPiece{joined, joined};
    }
    if (!acc) return TextPiece{addTextConstant(""), ""};
    return *acc;
}

}  // namespace azora
