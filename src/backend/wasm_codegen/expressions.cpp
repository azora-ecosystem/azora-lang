// WasmCodegen: expressions - each lowers to a folded S-expression - with the
// operators, 128-bit arithmetic, numeric and erased conversions, and spec
// dispatch.
#include "backend/wasm_codegen.h"

#include "backend/wide_int.h"
#include "base/failure.h"
#include "base/numbers.h"
#include "base/text.h"

namespace azora {

std::string WasmCodegen::emitExpr(const IrExpr& expr) {
    std::string value = emitRawExpr(expr);
    IrType type = typeOf(expr);
    const IrTypeInteger* integer = irAs<IrTypeInteger>(type);
    if (integer == nullptr || integer->bits >= 32) return value;
    if (integer->isSigned) {
        std::string shift = str(32 - integer->bits);
        return "(i32.shr_s (i32.shl " + value + " (i32.const " + shift + ")) (i32.const " + shift + "))";
    }
    return "(i32.and " + value + " (i32.const " + str((long long)((int64_t{1} << integer->bits) - 1)) + "))";
}

std::string WasmCodegen::emitRawExpr(const IrExpr& expr) {
    switch (expr.kind()) {
    case IrExprKind::UnitLiteral: return "(i32.const 0)";
    case IrExprKind::IntLiteral: {
        const IrExprIntLiteral& e = cast<IrExprIntLiteral>(expr);
        // WebAssembly's widest integer is 64 bits: a 128-bit literal is its
        // two 64-bit halves, from its own digits. A `ULong` past `Long.MAX` is
        // still 64 bits, written as its pattern.
        if (isWide(e.type)) {
            WideInt bits = WideInt::parse(e.text ? *e.text : str((long long)e.value), 128, false);
            return "(v128.const i64x2 " + str((long long)bits.toLong()) + " " + str((long long)bits.shiftedRight(64).toLong()) + ")";
        }
        if (e.text) {
            std::string digits = replaceAll(*e.text, "_", "");
            const IrTypeInteger* integer = irAs<IrTypeInteger>(e.type);
            bool fits = integer != nullptr && integer->bits <= 64 &&
                        (integer->isSigned ? toLongOrNull(digits, 10).has_value() : toULongOrNull(digits, 10).has_value());
            if (!fits) fail("a " + toString(e.type) + " literal '" + *e.text + "' is wider than WebAssembly's integers");
        }
        return "(" + wasmType(e.type) + ".const " + str((long long)e.value) + ")";
    }
    case IrExprKind::DoubleLiteral: {
        const IrExprDoubleLiteral& e = cast<IrExprDoubleLiteral>(expr);
        return "(" + wasmType(e.type) + ".const " + doubleText(e.value) + ")";
    }
    case IrExprKind::BoolLiteral: return cast<IrExprBoolLiteral>(expr).value ? "(i32.const 1)" : "(i32.const 0)";
    case IrExprKind::CharLiteral: return "(i32.const " + str(cast<IrExprCharLiteral>(expr).value) + ")";
    case IrExprKind::StringLiteral: return "(i32.const " + str(internString(cast<IrExprStringLiteral>(expr).value)) + ")";
    case IrExprKind::EnumLiteral: return "(i32.const " + str(internString(cast<IrExprEnumLiteral>(expr).variant)) + ")";
    case IrExprKind::EnumToString: {
        // An erased one is a caught error: the name of its case.
        const IrExpr& value = cast<IrExprEnumToString>(expr).value;
        return coerceWasm(emitExpr(value), typeOf(value), IrTypes::string());
    }
    case IrExprKind::Var: {
        const IrExprVar& e = cast<IrExprVar>(expr);
        // The null reference. No object lives at address 0: string data and
        // the heap both start above the string base. It is typed `Any`, so
        // each destination narrows it to its own slot.
        if (e.name == "__null") return WASM_NULL;
        std::string worked = lazyInitialization(e.name);
        std::string value = loadVariable(e.name, e.type);
        return worked.empty() ? value : cat({"(block (result ", wasmType(e.type), ") ", worked, " ", value, ")"});
    }
    case IrExprKind::Unary: {
        const IrExprUnary& e = cast<IrExprUnary>(expr);
        if (irIs<IrTypeVector>(e.type)) return emitVectorUnary(e);
        if (isWide(e.type) && e.op != IrUnaryOp::NOT) {
            usesWide = true;
            if (e.op == IrUnaryOp::NEG) return "(call $__w_sub (v128.const i64x2 0 0) " + emitExpr(e.operand) + ")";
            return "(v128.not " + emitExpr(e.operand) + ")";
        }
        switch (e.op) {
        case IrUnaryOp::NEG: {
            std::string p = numPrefix(e.type);
            if (p == "f64" || p == "f32") return "(" + p + ".neg " + emitExpr(e.operand) + ")";
            return "(" + p + ".sub (" + p + ".const 0) " + emitExpr(e.operand) + ")";
        }
        case IrUnaryOp::NOT: return "(i32.eqz " + emitExpr(e.operand) + ")";
        case IrUnaryOp::BIT_NOT: {
            std::string p = numPrefix(e.type);
            return "(" + p + ".xor " + emitExpr(e.operand) + " (" + p + ".const -1))";
        }
        }
        AZORA_UNREACHABLE();
    }
    case IrExprKind::IncDec: {
        const IrExprIncDec& e = cast<IrExprIncDec>(expr);
        IrType type = typeOf(expr);
        std::string read = emitExpr(IrExpr(e.target));
        std::string scalar = wasmType(type);
        std::string old = newTemp(scalar);
        std::string updated = newTemp(scalar);
        std::string op = e.delta > 0 ? scalar + ".add" : scalar + ".sub";
        std::string write = storeVariable(e.target->name, type, "(local.get " + updated + ")");
        // Save the old value before writing. A textual local.get emitted after
        // the write would return the new value even for postfix.
        std::string step;
        if (isWide(type)) {
            usesWide = true;
            step = std::string("(call $__w_") + (e.delta > 0 ? "add" : "sub") + " (local.get " + old + ") (v128.const i64x2 1 0))";
        } else {
            step = "(" + op + " (local.get " + old + ") (" + scalar + ".const 1))";
        }
        return "(block (result " + scalar + ") (local.set " + old + " " + read + ") " + "(local.set " + updated + " " + step + ") " +
               write + " (local.get " + (e.prefix ? updated : old) + "))";
    }
    case IrExprKind::Binary: return emitBinary(cast<IrExprBinary>(expr));
    case IrExprKind::Call: return emitCall(cast<IrExprCall>(expr));
    case IrExprKind::Await: return emitExpr(cast<IrExprAwait>(expr).value);
    case IrExprKind::Spread: fail("WebAssembly cannot expand a spread into fixed call parameters yet");
    case IrExprKind::Index: {
        const IrExprIndex& e = cast<IrExprIndex>(expr);
        if (irIs<IrTypeString>(typeOf(e.target))) {
            // Code point `i`, as `charAt` reads it.
            useUtf8();
            size_t mark = lentValues.size();
            std::string text = emitExpr(e.target);
            return freeLentValues(cat({"(call $__char_at ", text, " ", emitAs(e.index, IrTypes::intType()), ")"}), e.type, mark);
        }
        size_t mark = lentValues.size();
        std::string element = emitRead(expr);
        return freeLentValues(element, e.type, mark);
    }
    case IrExprKind::Member: {
        const IrExprMember& e = cast<IrExprMember>(expr);
        size_t mark = lentValues.size();
        std::string value = emitRead(expr);
        return freeLentValues(value, e.type, mark);
    }
    case IrExprKind::MethodCall: return emitMethodCall(cast<IrExprMethodCall>(expr));
    case IrExprKind::StructCtor: return emitStructCtor(cast<IrExprStructCtor>(expr));
    case IrExprKind::ArrayLiteral: return emitArrayLiteral(cast<IrExprArrayLiteral>(expr));
    case IrExprKind::NumCast: return emitNumCast(cast<IrExprNumCast>(expr));
    case IrExprKind::IfExpr: {
        const IrExprIfExpr& e = cast<IrExprIfExpr>(expr);
        std::string t = wasmType(e.type);
        return cat({"(if (result ", t, ") ", emitExpr(e.condition), " (then ", emitAs(e.thenExpr, e.type), ") (else ",
                    emitAs(e.elseExpr, e.type), "))"});
    }
    case IrExprKind::StringTemplate: return emitTemplate(cast<IrExprStringTemplate>(expr));
    case IrExprKind::CatchExpr: return emitCatchExpr(cast<IrExprCatchExpr>(expr));
    case IrExprKind::Lambda: return emitClosure(cast<IrExprLambda>(expr));
    case IrExprKind::TupleLit: return emitTupleLit(cast<IrExprTupleLit>(expr));
    case IrExprKind::TupleAccess: {
        size_t mark = lentValues.size();
        std::string part = emitRead(expr);
        return freeLentValues(part, cast<IrExprTupleAccess>(expr).type, mark);
    }
    case IrExprKind::SetLit:
    case IrExprKind::MapLit: fail("WebAssembly cannot lower a built-in " + shown(typeOf(expr)) + " literal yet");
    // A variant has no layout here yet; a match on one that always failed,
    // or a value that was always zero, would be a program that runs wrong.
    case IrExprKind::VariantLit: fail("WebAssembly cannot lower an anonymous variant value yet");
    case IrExprKind::SlotPattern: {
        const IrExprSlotPattern& e = cast<IrExprSlotPattern>(expr);
        fail("WebAssembly cannot match variant '" + e.slotName + "." + e.variantName + "' yet");
    }
    default: AZORA_UNREACHABLE();
    }
}

/** [value], which is read more than once, as a side of a flagged equality. A plain value is always present. */
WasmCodegen::EqualitySide WasmCodegen::equalitySide(const std::string& value, const IrType& type) {
    if (!isFlagged(type)) return EqualitySide{"", "(i32.const 1)", value, type};
    IrType inner = nullableInner(irCast<IrTypeNullable>(type));
    return EqualitySide{"", presenceOf(value), unerase(heldBits(value), inner), inner};
}

/** [e] as a side of a flagged equality, held in a temporary. */
WasmCodegen::EqualitySide WasmCodegen::equalitySide(const IrExpr& e) {
    IrType type = typeOf(e);
    std::string t = newTemp(wasmType(type));
    std::string set = cat({"(local.set ", t, " ", emitExpr(e), ")"});
    EqualitySide side = equalitySide("(local.get " + t + ")", type);
    side.set = set;
    return side;
}

/** Whether two sides that are set are equal, as an i32: neither holds a value, or both hold equal ones. */
std::string WasmCodegen::sidesEqual(const EqualitySide& l, const EqualitySide& r) {
    std::string same;
    if (isWide(l.type) || isWide(r.type)) {
        // Read from their cells: address 0, where an absent side reads, is memory too, and the flags decide for it.
        IrType common = isWide(l.type) ? l.type : r.type;
        same = cat({"(i64x2.all_true (i64x2.eq ", coerceWasm(l.value, l.type, common), " ", coerceWasm(r.value, r.type, common), "))"});
    } else if (isNumericWasm(l.type) && isNumericWasm(r.type)) {
        IrType common = commonNumericWasm(l.type, r.type);
        same = cat({"(", numPrefix(common), ".eq ", coerceWasm(l.value, l.type, common), " ", coerceWasm(r.value, r.type, common), ")"});
    } else if (irIs<IrTypeBool>(l.type) && irIs<IrTypeBool>(r.type)) {
        same = "(i32.eq " + l.value + " " + r.value + ")";
    } else {
        // An erased value compares by its bits, as erased `==` does.
        same = cat({"(i64.eq ", erase(l.value, l.type), " ", erase(r.value, r.type), ")"});
    }
    std::string held = "(i32.and (i32.and " + l.present + " " + r.present + ") " + same + ")";
    std::string neither = "(i32.eqz (i32.or " + l.present + " " + r.present + "))";
    return "(i32.or " + held + " " + neither + ")";
}

/**
 * `==` or `!=` with a flagged nullable on a side. Against `null` it asks for
 * the flag. Two nullables are equal when neither holds a value, or both hold
 * equal values; a nullable equals a plain value it holds.
 */
std::string WasmCodegen::emitFlaggedEquality(const IrExprBinary& expr) {
    bool eq = expr.op == IrBinaryOp::EQ;
    if (isNullLiteral(expr.left) || isNullLiteral(expr.right)) {
        const IrExpr& side = isNullLiteral(expr.right) ? expr.left : expr.right;
        std::string present = presenceOf(emitExpr(side));
        return eq ? "(i32.eqz " + present + ")" : present;
    }
    EqualitySide l = equalitySide(expr.left);
    EqualitySide r = equalitySide(expr.right);
    std::string equal = sidesEqual(l, r);
    return "(block (result i32) " + l.set + " " + r.set + " " + (eq ? equal : "(i32.eqz " + equal + ")") + ")";
}

/** What [expr] - an element, a member, a part of a tuple - reads. What was made only to be read from is still there (freeLentValues). */
std::string WasmCodegen::emitRead(const IrExpr& expr) {
    if (const IrExprIndex* e = as<IrExprIndex>(expr)) {
        IrType element = elementType(e->target);
        return coerceWasm(cat({"(", wasmLoad(element), " ", elemAddr(e->target, e->index), ")"}), element, e->type);
    }
    if (const IrExprTupleAccess* e = as<IrExprTupleAccess>(expr)) {
        IrType targetType = typeOf(e->target);
        const IrTypeTuple* tuple = irAs<IrTypeTuple>(targetType);
        if (tuple == nullptr) {
            fail("tuple component ." + str(e->index) + " of " + toString(targetType) + " has no tuple layout");
        }
        return emitTupleComponent(emitExpr(e->target), tuple->elements, e->index, e->type);
    }
    const IrExprMember& e = cast<IrExprMember>(expr);
    IrType targetType = typeOf(e.target);
    if (isPackTarget(e.target)) {
        FieldSlot field = fieldSlot(e.target, e.name);
        return coerceWasm(cat({"(", wasmLoad(field.type), " ", fieldAddr(e.target, e.name), ")"}), field.type, e.type);
    }
    if (specMember(targetType, e.name)) return emitDispatch(e.target, e.name, {}, e.type);
    if ((e.name == "length" || e.name == "size") && irIs<IrTypeString>(targetType)) {
        useUtf8();
        return "(call $__str_length " + emitExpr(e.target) + ")";
    }
    if (e.name == "length" || e.name == "size") return "(i32.load " + emitExpr(e.target) + ")";
    if (e.name == "data") return "(i32.add " + emitExpr(e.target) + " (i32.const 4))";
    if (e.name == "hash" && !irIs<IrTypeNamed>(targetType)) return emitBuiltinHash(e.target);
    fail("no WebAssembly storage for member '" + e.name + "' of " + toString(targetType));
}

/** What [expr] computes, freeing the values made only to be operands of it. */
std::string WasmCodegen::emitBinary(const IrExprBinary& expr) {
    size_t mark = lentValues.size();
    std::string value = emitBinaryValue(expr);
    return freeLentValues(value, expr.type, mark);
}

std::string WasmCodegen::emitBinaryValue(const IrExprBinary& expr) {
    IrType leftType = typeOf(expr.left);
    IrType rightType = typeOf(expr.right);
    if (irIs<IrTypeVector>(leftType) && irIs<IrTypeVector>(rightType)) return emitVectorBinary(expr);
    // A nullable added to a String is written as interpolating it writes: `null` when it holds nothing.
    bool concatenation = expr.op == IrBinaryOp::ADD && irIs<IrTypeString>(expr.type);
    if ((isFlagged(leftType) || isFlagged(rightType)) && !concatenation) {
        if (expr.op == IrBinaryOp::EQ || expr.op == IrBinaryOp::NEQ) return emitFlaggedEquality(expr);
        // Anywhere else the checker has narrowed the operand to a value it
        // holds (`if x != null { x + 1 }`): the operation applies to that.
        auto held = [this](const IrExpr& side) -> IrExpr {
            IrType sideType = typeOf(side);
            if (irIs<IrTypeNullable>(sideType) && isFlagged(sideType)) {
                return make(arena, IrExprNumCast{side, nullableInner(irCast<IrTypeNullable>(sideType))});
            }
            return side;
        };
        IrType resultType = expr.type;
        IrType computed = irIs<IrTypeNullable>(resultType) && isFlagged(resultType) ? nullableInner(irCast<IrTypeNullable>(resultType))
                                                                                   : resultType;
        IrExprBinary* narrowed = make(arena, IrExprBinary{held(expr.left), expr.op, held(expr.right), computed});
        return coerceWasm(emitBinary(*narrowed), computed, resultType);
    }
    // Text that may be null compares by content when both sides hold some. The
    // `null` literal is an address, also once narrowed to the other side's type.
    bool equality = expr.op == IrBinaryOp::EQ || expr.op == IrBinaryOp::NEQ;
    auto isNull = [](const IrExpr& side) {
        const IrExprNumCast* cast = as<IrExprNumCast>(side);
        return isNullLiteral(cast != nullptr ? cast->value : side);
    };
    if (equality && isNull(expr.left) != isNull(expr.right)) {
        // A constant an optional was given is read at its own type, which has no null.
        const IrExpr& side = isNull(expr.right) ? expr.left : expr.right;
        const char* answer = expr.op == IrBinaryOp::EQ ? "(i32.const 0)" : "(i32.const 1)";
        if (!mayBeNull(typeOf(side))) return "(block (result i32) (drop " + emitExpr(side) + ") " + answer + ")";
    }
    if (equality && (isNullableText(leftType) || isNullableText(rightType)) && !isNull(expr.left) && !isNull(expr.right)) {
        const IrType& text = isNullableText(leftType) ? leftType : rightType;
        std::string left = emitAs(expr.left, text);
        std::string right = emitAs(expr.right, text);
        std::string equal = textEq(left, right, true);
        return expr.op == IrBinaryOp::EQ ? equal : "(i32.eqz " + equal + ")";
    }
    // An erased operand meets a concrete one as the concrete type, which is
    // what it holds; comparing `T` with `null` reads the reference width.
    if (irIs<IrTypeAny>(leftType) != irIs<IrTypeAny>(rightType)) {
        IrType concrete = irIs<IrTypeAny>(leftType) ? rightType : leftType;
        auto narrow = [this, &concrete](const IrExpr& side) -> IrExpr {
            if (irIs<IrTypeAny>(typeOf(side))) return make(arena, IrExprNumCast{side, concrete});
            return side;
        };
        // An erased result (`x + 1` for `x: T`) is computed as the concrete type and erased again.
        IrExprBinary* narrowed =
            make(arena, IrExprBinary{narrow(expr.left), expr.op, narrow(expr.right), irIs<IrTypeAny>(expr.type) ? concrete : expr.type});
        return coerceWasm(emitBinary(*narrowed), narrowed->type, expr.type);
    }
    const IrExpr& l = expr.left;
    const IrExpr& r = expr.right;
    // Logical operators evaluate the right operand only when needed. Wasm's
    // integer and/or instructions eagerly evaluate both operands; those
    // instructions implement only the distinct bitwise operators.
    if (expr.op == IrBinaryOp::AND) {
        return cat({"(if (result i32) ", emitExpr(l), " (then ", emitExpr(r), ") (else (i32.const 0)))"});
    }
    if (expr.op == IrBinaryOp::OR) {
        return cat({"(if (result i32) ", emitExpr(l), " (then (i32.const 1)) (else ", emitExpr(r), "))"});
    }
    // A String added to anything else adds what interpolating it writes.
    if (expr.op == IrBinaryOp::ADD && irIs<IrTypeString>(expr.type)) return joinText(textOf(l), textOf(r)).text;
    if (expr.op == IrBinaryOp::MUL && irIs<IrTypeString>(leftType) && irEquals(rightType, IrTypes::intType())) {
        usesAlloc = true;
        usesRepeat = true;
        return cat({"(call $__str_repeat ", emitExpr(l), " ", emitExpr(r), ")"});
    }
    if (expr.op == IrBinaryOp::MUL && irEquals(leftType, IrTypes::intType()) && irIs<IrTypeString>(rightType)) {
        usesAlloc = true;
        usesRepeat = true;
        return cat({"(call $__str_repeat ", emitExpr(r), " ", emitExpr(l), ")"});
    }
    if (irIs<IrTypeString>(leftType) && (expr.op == IrBinaryOp::EQ || expr.op == IrBinaryOp::NEQ)) {
        std::string left = emitExpr(l);
        std::string eq = textEq(left, emitExpr(r), false);
        return expr.op == IrBinaryOp::EQ ? eq : "(i32.eqz " + eq + ")";
    }
    // Strings order by code point, which over UTF-8 is byte order.
    const char* relational = expr.op == IrBinaryOp::LT    ? "lt_s"
                             : expr.op == IrBinaryOp::LTE ? "le_s"
                             : expr.op == IrBinaryOp::GT  ? "gt_s"
                             : expr.op == IrBinaryOp::GTE ? "ge_s"
                                                          : nullptr;
    if (irIs<IrTypeString>(leftType) && relational != nullptr) {
        usesStrCmp = true;
        return cat({"(i32.", relational, " (call $__str_cmp ", emitExpr(l), " ", emitExpr(r), ") (i32.const 0))"});
    }
    // The slot of a type parameter does not say what it holds: as an integer it would compute, and be wrong for a real.
    if (irIs<IrTypeAny>(leftType) && expr.op != IrBinaryOp::EQ && expr.op != IrBinaryOp::NEQ) {
        fail(std::string("WebAssembly cannot apply ") + name(expr.op) + " to " + toString(leftType) + " yet (in '" + currentFunctionName + "')");
    }
    if (isWide(leftType) || isWide(rightType) || isWide(expr.type)) return emitWideBinary(expr.op, l, r, expr.type);
    // Mixed numeric operands widen to a common type so the machine op sees two
    // operands of one Wasm type; a shift is done at the left one's.
    bool bothNum = isNumericWasm(leftType) && isNumericWasm(rightType);
    IrType opType = bothNum && !isShift(expr.op) ? commonNumericWasm(leftType, rightType) : leftType;
    std::string p = numPrefix(opType);
    bool u = isUnsigned(opType);
    bool flt = p == "f64" || p == "f32";
    std::string sign = u ? "u" : "s";
    std::string instr;
    switch (expr.op) {
    case IrBinaryOp::ADD: instr = p + ".add"; break;
    case IrBinaryOp::SUB: instr = p + ".sub"; break;
    case IrBinaryOp::MUL: instr = p + ".mul"; break;
    case IrBinaryOp::DIV: instr = flt ? p + ".div" : p + ".div_" + sign; break;
    case IrBinaryOp::MOD: instr = p + ".rem_" + sign; break;
    case IrBinaryOp::EQ: instr = p + ".eq"; break;
    case IrBinaryOp::NEQ: instr = p + ".ne"; break;
    case IrBinaryOp::LT: instr = flt ? p + ".lt" : p + ".lt_" + sign; break;
    case IrBinaryOp::LTE: instr = flt ? p + ".le" : p + ".le_" + sign; break;
    case IrBinaryOp::GT: instr = flt ? p + ".gt" : p + ".gt_" + sign; break;
    case IrBinaryOp::GTE: instr = flt ? p + ".ge" : p + ".ge_" + sign; break;
    case IrBinaryOp::AND:
    case IrBinaryOp::OR: fail("Logical operators must use short-circuit control flow");
    case IrBinaryOp::BIT_AND: instr = p + ".and"; break;
    case IrBinaryOp::BIT_OR: instr = p + ".or"; break;
    case IrBinaryOp::BIT_XOR: instr = p + ".xor"; break;
    case IrBinaryOp::SHL: instr = p + ".shl"; break;
    case IrBinaryOp::SHR: instr = p + ".shr_" + sign; break;
    case IrBinaryOp::USHR: instr = p + ".shr_u"; break;
    }
    std::string lv = bothNum ? coerceWasm(emitExpr(l), leftType, opType) : emitExpr(l);
    if (isShift(expr.op) && !flt) {
        const IrTypeInteger* integer = irAs<IrTypeInteger>(opType);
        int32_t width = integer ? integer->bits : irIs<IrTypeChar>(opType) ? 32 : 64;
        // A narrow integer is held with its sign spread over the bits above it, which are not its own.
        bool spread = expr.op == IrBinaryOp::USHR && !u && width < 32;
        if (spread) lv = "(i32.and " + lv + " (i32.const " + str((1 << width) - 1) + "))";
        return "(" + instr + " " + lv + " " + emitShiftCount(r, rightType, opType, width) + ")";
    }
    std::string rv = bothNum ? coerceWasm(emitExpr(r), rightType, opType) : emitExpr(r);
    if (expr.op == IrBinaryOp::MOD && flt) {
        // The remainder of a float, as C's `fmod` and LLVM's `frem` give it -
        // exact - computed in f64, where an f32 remainder is exact too.
        usesFmod = true;
        if (p == "f64") return "(call $__fmod " + lv + " " + rv + ")";
        return "(f32.demote_f64 (call $__fmod (f64.promote_f32 " + lv + ") (f64.promote_f32 " + rv + ")))";
    }
    return "(" + instr + " " + lv + " " + rv + ")";
}

/**
 * The count [count] shifts by, as an [opType]. One outside [width] stops the
 * program, as on every target; WebAssembly alone would take it modulo the
 * width. It is checked at the wider of the two types, so narrowing it hides
 * nothing.
 */
std::string WasmCodegen::emitShiftCount(const IrExpr& count, const IrType& countType, const IrType& opType, int32_t width) {
    const IrExprIntLiteral* literal = as<IrExprIntLiteral>(count);
    std::string value = emitExpr(count);
    if (literal && literal->value >= 0 && literal->value < width) return coerceWasm(value, countType, opType);
    bool wider = numPrefix(countType) == "i64" && numPrefix(opType) != "i64";
    if (!wider) value = coerceWasm(value, countType, opType);
    std::string p = numPrefix(wider ? countType : opType);
    std::string held = newTemp(p);
    std::string checked = "(block (result " + p + ") (local.set " + held + " " + value + ") (if (" + p + ".ge_u (local.get " + held + ") (" + p +
                          ".const " + str((long long)width) + ")) (then unreachable)) (local.get " + held + "))";
    return wider ? coerceWasm(checked, countType, opType) : checked;
}

/** `Cent` or `UCent`: 128 bits, held in a `v128`. */
// static
bool WasmCodegen::isWide(const IrType& type) {
    return irEquals(type, IrTypes::cent()) || irEquals(type, IrTypes::ucent());
}

/**
 * `a op b` at 128 bits, through the runtime (rtWide()): WebAssembly's integers
 * stop at 64. Both sides are read at the wide operand's type; a shift's count
 * is an `Int`.
 */
std::string WasmCodegen::emitWideBinary(IrBinaryOp op, const IrExpr& l, const IrExpr& r, const IrType& resultType) {
    usesWide = true;
    IrType leftType = typeOf(l);
    IrType rightType = typeOf(r);
    IrType wideType = isWide(leftType) ? leftType : isWide(rightType) ? rightType : resultType;
    if (!isWide(wideType)) failWith(FailureKind::NoSuchElement, "Collection contains no element matching the predicate.");
    bool isSigned = irEquals(wideType, IrTypes::cent());
    std::string a = coerceWasm(emitExpr(l), leftType, wideType);
    if (isShift(op)) {
        // The runtime checks an `Int`; a wider count is checked before it becomes one.
        std::string count = numPrefix(rightType) == "i64" ? emitShiftCount(r, rightType, IrTypes::intType(), 128)
                                                          : coerceWasm(emitExpr(r), rightType, IrTypes::intType());
        if (op == IrBinaryOp::SHL) return "(call $__w_shl " + a + " " + count + ")";
        return "(call $__w_shr " + a + " " + count + " (i32.const " + (isSigned && op == IrBinaryOp::SHR ? "1" : "0") + "))";
    }
    std::string b = coerceWasm(emitExpr(r), rightType, wideType);
    std::string less = isSigned ? "__w_lt_s" : "__w_lt_u";
    std::string flag = isSigned ? "1" : "0";
    switch (op) {
    case IrBinaryOp::ADD: return "(call $__w_add " + a + " " + b + ")";
    case IrBinaryOp::SUB: return "(call $__w_sub " + a + " " + b + ")";
    case IrBinaryOp::MUL: return "(call $__w_mul " + a + " " + b + ")";
    case IrBinaryOp::DIV: return "(call $__w_div " + a + " " + b + " (i32.const " + flag + ") (i32.const 0))";
    case IrBinaryOp::MOD: return "(call $__w_div " + a + " " + b + " (i32.const " + flag + ") (i32.const 1))";
    case IrBinaryOp::EQ: return "(i64x2.all_true (i64x2.eq " + a + " " + b + "))";
    case IrBinaryOp::NEQ: return "(i32.eqz (i64x2.all_true (i64x2.eq " + a + " " + b + ")))";
    case IrBinaryOp::LT: return "(call $" + less + " " + a + " " + b + ")";
    case IrBinaryOp::GT: return "(call $" + less + " " + b + " " + a + ")";
    case IrBinaryOp::LTE: return "(i32.eqz (call $" + less + " " + b + " " + a + "))";
    case IrBinaryOp::GTE: return "(i32.eqz (call $" + less + " " + a + " " + b + "))";
    case IrBinaryOp::BIT_AND: return "(v128.and " + a + " " + b + ")";
    case IrBinaryOp::BIT_OR: return "(v128.or " + a + " " + b + ")";
    case IrBinaryOp::BIT_XOR: return "(v128.xor " + a + " " + b + ")";
    default: fail(std::string("WebAssembly cannot apply ") + name(op) + " to 128-bit integers");
    }
}

/** A number of [from] - an integer, a float or a `Char` - as 128 bits, or 128 bits as [to]. */
std::string WasmCodegen::wideConversion(const std::string& value, const IrType& from, const IrType& to) {
    usesWide = true;
    if (isWide(to)) {
        if (isWide(from)) return value;
        int signedSource = isUnsigned(from) ? 0 : 1;
        std::string fromType = wasmType(from);
        if (fromType == "i64") return "(call $__w_from_i64 " + value + " (i32.const " + str(signedSource) + "))";
        if (fromType == "f64") return "(call $__w_from_f64 " + value + ")";
        if (fromType == "f32") return "(call $__w_from_f64 (f64.promote_f32 " + value + "))";
        return std::string("(call $__w_from_i64 (i64.extend_i32_") + (signedSource == 0 ? "u" : "s") + " " + value + ") (i32.const " +
               str(signedSource) + "))";
    }
    std::string isSigned = irEquals(from, IrTypes::cent()) ? "1" : "0";
    std::string toType = wasmType(to);
    if (toType == "i64") return "(i64x2.extract_lane 0 " + value + ")";
    if (toType == "f64") return "(call $__w_to_f64 " + value + " (i32.const " + isSigned + "))";
    if (toType == "f32") return "(call $__w_to_f32 " + value + " (i32.const " + isSigned + "))";
    return "(i32.wrap_i64 (i64x2.extract_lane 0 " + value + "))";
}

// static
bool WasmCodegen::isNumericWasm(const IrType& t) {
    return IrTypes::isInteger(t) || IrTypes::isFloat(t) || irIs<IrTypeChar>(t);
}

IrType WasmCodegen::commonNumericWasm(const IrType& a, const IrType& b) {
    if (irEquals(a, b)) return a;
    if (IrTypes::isFloat(a) || IrTypes::isFloat(b)) {
        if (irIs<IrTypeDouble>(a) || irIs<IrTypeDouble>(b) || irIs<IrTypeQuad>(a) || irIs<IrTypeQuad>(b)) return IrTypes::doubleType();
        return IrTypes::floatType();
    }
    // Widen ints: i64 types win over i32 types.
    bool aWide = wasmType(a) == "i64";
    bool bWide = wasmType(b) == "i64";
    return aWide || !bWide ? a : b;
}

/** Whether a value of type [from], a pack, reaches type [to], a spec it implements or an optional one, through a view of it. */
bool WasmCodegen::seenThroughView(const IrType& from, const IrType& to) {
    const IrTypeNullable* optional = irAs<IrTypeNullable>(to);
    const IrTypeNamed* toNamed = irAs<IrTypeNamed>(optional ? optional->inner : to);
    const IrTypeNamed* fromNamed = irAs<IrTypeNamed>(from);
    return toNamed && specTables.count(toNamed->name) && fromNamed && specTypeIds.count(fromNamed->name) &&
           !specTables.count(fromNamed->name);
}

/**
 * [arg] when it is a pack seen through a spec, given to [parameter], a type
 * parameter's erased slot: the call bound the type parameter to that spec.
 */
const IrExprNumCast* WasmCodegen::viewAtErased(const IrExpr& arg, const IrType& parameter) {
    const IrExprNumCast* view = as<IrExprNumCast>(arg);
    return view && irIs<IrTypeAny>(parameter) && seenThroughView(typeOf(view->value), view->type) ? view : nullptr;
}

/** Emits a Wasm numeric conversion of [value] from [from] to [to] (no-op when the Wasm type is unchanged). */
std::string WasmCodegen::coerceWasm(const std::string& value, const IrType& from, const IrType& to) {
    // A task ran where it was started: it is what it answered.
    if (const IrTypeTask* task = irAs<IrTypeTask>(from)) return coerceWasm(value, task->result, to);
    if (const IrTypeTask* task = irAs<IrTypeTask>(to)) return coerceWasm(value, from, task->result);
    if (seenThroughView(from, to)) {
        std::string box;
        return boxForSpec(value, irCast<IrTypeNamed>(from).name, box);
    }
    if (std::optional<std::string> nullable = coerceNullable(value, from, to)) return *nullable;
    checkSharedElements(from, to);
    std::string ft = wasmType(from);
    std::string tt = wasmType(to);
    if (ft == tt) return value;
    if ((isWide(from) && isNumericWasm(to)) || (isWide(to) && isNumericWasm(from))) return wideConversion(value, from, to);
    // Crossing an erased boundary keeps the value's bits rather than
    // converting its number: a Double travels as its IEEE pattern.
    if (irIs<IrTypeAny>(from)) return unerase(value, to);
    if (irIs<IrTypeAny>(to)) return erase(value, from);
    if ((ft == "f32" || ft == "f64") && (tt == "i32" || tt == "i64")) return realToInteger(value, from, to);
    std::string su = isUnsigned(from) ? "u" : "s";
    std::string pair = ft + "-" + tt;
    std::string op;
    if (pair == "i32-i64") op = "i64.extend_i32_" + su;
    else if (pair == "i64-i32") op = "i32.wrap_i64";
    else if (pair == "i32-f64") op = "f64.convert_i32_" + su;
    else if (pair == "i32-f32") op = "f32.convert_i32_" + su;
    else if (pair == "i64-f64") op = "f64.convert_i64_" + su;
    else if (pair == "i64-f32") op = "f32.convert_i64_" + su;
    else if (pair == "f32-f64") op = "f64.promote_f32";
    else if (pair == "f64-f32") op = "f32.demote_f64";
    else return value;
    return "(" + op + " " + value + ")";
}

/**
 * The real number [value] of [from] as an integer of [to]: truncated and
 * saturated to the integer's range, NaN being 0, as on every target. A Byte or
 * a Short saturates the 32-bit result once more, to its own range.
 */
std::string WasmCodegen::realToInteger(const std::string& value, const IrType& from, const IrType& to) {
    bool u = isUnsigned(to);
    std::string tt = wasmType(to);
    std::string converted = "(" + tt + ".trunc_sat_" + wasmType(from) + "_" + (u ? "u" : "s") + " " + value + ")";
    const IrTypeInteger* integer = irAs<IrTypeInteger>(to);
    if (!integer || integer->bits >= 32) return converted;
    int64_t most = u ? ((int64_t)1 << integer->bits) - 1 : ((int64_t)1 << (integer->bits - 1)) - 1;
    int64_t least = u ? 0 : -most - 1;
    std::string held = newTemp("i32");
    std::string sign = u ? "_u" : "_s";
    std::string low = "(select (i32.const " + str((long long)least) + ") (local.tee " + held + " " + converted + ") (i32.lt" + sign +
                      " (local.get " + held + ") (i32.const " + str((long long)least) + ")))";
    return "(select (i32.const " + str((long long)most) + ") " + low + " (i32.gt" + sign + " (local.get " + held + ") (i32.const " +
           str((long long)most) + ")))";
}

/** [value] of type [from] as the eight-byte bits of an erased slot. */
std::string WasmCodegen::erase(const std::string& value, const IrType& from) {
    if (irIs<IrTypeHalf>(from)) fail("WebAssembly cannot hold a Half in an eight-byte slot yet: it has no 16-bit float");
    std::string type = wasmType(from);
    if (type == "i64") return value;
    if (type == "v128") {
        // Sixteen bytes do not fit the slot's eight: the slot holds a cell's address.
        usesAlloc = true;
        usesWide = true;
        return "(i64.extend_i32_u (call $__w_box " + value + "))";
    }
    if (type == "f64") return "(i64.reinterpret_f64 " + value + ")";
    if (type == "f32") return "(i64.extend_i32_u (i32.reinterpret_f32 " + value + "))";
    return std::string("(i64.extend_i32_") + (isUnsigned(from) ? "u" : "s") + " " + value + ")";
}

/** The erased bits [value] read back as a value of [to]. */
std::string WasmCodegen::unerase(const std::string& value, const IrType& to) {
    if (irIs<IrTypeHalf>(to)) fail("WebAssembly cannot hold a Half in an eight-byte slot yet: it has no 16-bit float");
    std::string type = wasmType(to);
    if (type == "i64") return value;
    if (type == "v128") return "(v128.load (i32.wrap_i64 " + value + "))";
    if (type == "f64") return "(f64.reinterpret_i64 " + value + ")";
    if (type == "f32") return "(f32.reinterpret_i32 (i32.wrap_i64 " + value + "))";
    return "(i32.wrap_i64 " + value + ")";
}

/**
 * A pack seen through a spec it implements: `[type id, pack pointer]`, which
 * is what the spec's dispatchers switch on. A spec value passed on as a spec
 * keeps its box. [box] is the local that holds it: a new one unless given.
 */
std::string WasmCodegen::boxForSpec(const std::string& value, const std::string& implementer, std::string& box) {
    usesAlloc = true;
    if (box.empty()) box = newTemp("i32");
    return "(block (result i32) (local.set " + box + " (call $__alloc (i32.const 8))) " + "(i32.store (local.get " + box +
           ") (i32.const " + str(specTypeId(implementer)) + ")) " + "(i32.store offset=4 (local.get " + box + ") " + value +
           ") (local.get " + box + "))";
}

/** Whether a value of [type] is a spec's, a box whose type id says which pack it shows. */
bool WasmCodegen::isSpecValue(const IrType& type) {
    const IrTypeNamed* named = irAs<IrTypeNamed>(type);
    return named && specTables.count(named->name);
}

/**
 * `value is P` for a [check] whose value is a spec's: whether the type id of
 * its box is that of one of the packs the check names.
 */
std::string WasmCodegen::specIsCheck(const IrExprCall& check) {
    std::string box = newTemp("i32");
    std::string tid = "(i32.load (local.get " + box + "))";
    std::string passes;
    for (size_t i = 1; i < check.args.size(); i++) {
        auto id = specTypeIds.find(cast<IrExprStringLiteral>(check.args[i]).value);
        if (id == specTypeIds.end()) continue;
        std::string same = "(i32.eq " + tid + " (i32.const " + str(id->second) + "))";
        passes = passes.empty() ? same : "(i32.or " + passes + " " + same + ")";
    }
    if (passes.empty()) passes = "(i32.const 0)";
    return "(block (result i32) (local.set " + box + " " + emitExpr(check.args.front()) + ") " + passes + ")";
}

/**
 * [value] as an argument for the parameter type [to]. A callee that
 * [looksOnly] is done with a spec's box when it returns: the box is added to
 * [lent], what the call site frees (see freeLent), and the pack in it stays its
 * owner's. Any other callee may keep the box.
 */
std::string WasmCodegen::emitArgument(const std::string& value, const IrType& from, const IrType& to, bool looksOnly,
                                      std::vector<std::string>& lent) {
    if (!looksOnly || !seenThroughView(from, to)) return coerceWasm(value, from, to);
    std::string box;
    std::string view = boxForSpec(value, irCast<IrTypeNamed>(from).name, box);
    lent.push_back("(call $__free (local.get " + box + "))");
    return view;
}

/** [argument] for the parameter type [to], as emitArgument does; see emitBranchViews for an `if` that chooses among packs. */
std::string WasmCodegen::emitArgumentOf(const IrExpr& argument, const IrType& to, bool looksOnly, std::vector<std::string>& lent) {
    if (!looksOnly || !viewedInBranches(argument, to)) return emitArgument(emitExpr(argument), typeOf(argument), to, looksOnly, lent);
    std::string box = newTemp("i32");
    lent.push_back("(call $__free (local.get " + box + "))");
    return emitBranchViews(argument, to, box);
}

/** Whether [value] is an `if` of the spec [to] one of whose branches is a pack, which it sees through a box. */
bool WasmCodegen::viewedInBranches(const IrExpr& value, const IrType& to) {
    const IrExprIfExpr* choice = as<IrExprIfExpr>(value);
    if (!choice || !irEquals(choice->type, to)) return false;
    for (const IrExpr* branch : {&choice->thenExpr, &choice->elseExpr}) {
        if (seenThroughView(typeOf(*branch), to) || viewedInBranches(*branch, to)) return true;
    }
    return false;
}

/**
 * [value], an `if` of the spec [to] whose branches are packs, for a callee that
 * only looks: the branch that runs boxes its pack in [box], which the call site
 * frees, as emitArgument does for a single pack. A branch that is already of
 * the spec is given as it is, and leaves [box] null.
 */
std::string WasmCodegen::emitBranchViews(const IrExpr& value, const IrType& to, const std::string& box) {
    IrType from = typeOf(value);
    if (seenThroughView(from, to)) {
        std::string held = box;
        return boxForSpec(emitExpr(value), irCast<IrTypeNamed>(from).name, held);
    }
    if (!viewedInBranches(value, to)) {
        return "(block (result " + wasmType(to) + ") (local.set " + box + " (i32.const 0)) " + coerceWasm(emitExpr(value), from, to) + ")";
    }
    const IrExprIfExpr& choice = cast<IrExprIfExpr>(value);
    return cat({"(if (result ", wasmType(to), ") ", emitExpr(choice.condition), " (then ", emitBranchViews(choice.thenExpr, to, box),
                ") (else ", emitBranchViews(choice.elseExpr, to, box), "))"});
}

std::optional<std::pair<const IrSpecTable*, const IrSpecMethod*>> WasmCodegen::specMember(const IrType& type,
                                                                                            const std::string& name) {
    const IrTypeNamed* named = irAs<IrTypeNamed>(type);
    if (named == nullptr) return std::nullopt;
    auto table = specTables.find(named->name);
    if (table == specTables.end()) return std::nullopt;
    for (const IrSpecMethod& method : table->second->methods) {
        if (method.name == name) return std::make_pair(table->second, &method);
    }
    return std::nullopt;
}

std::string WasmCodegen::emitMethodCall(const IrExprMethodCall& expr) {
    size_t mark = lentValues.size();
    std::string value = emitMethodCallValue(expr);
    return freeLentValues(value, expr.type, mark);
}

std::string WasmCodegen::emitMethodCallValue(const IrExprMethodCall& expr) {
    IrType targetType = typeOf(expr.target);
    if (!specMember(targetType, expr.name)) {
        fail("method '" + expr.name + "' of " + toString(targetType) + " is not supported by the WebAssembly target");
    }
    return emitDispatch(expr.target, expr.name, expr.args, expr.type);
}

/** A spec member called on a boxed receiver, through that member's dispatcher. */
std::string WasmCodegen::emitDispatch(const IrExpr& target, const std::string& name, const std::vector<IrExpr>& args,
                                      const IrType& type) {
    auto [table, method] = *specMember(typeOf(target), name);
    std::string dispatcher = "__dyn_" + table->specName + "_" + name;
    neededDispatchers.getOrPut(dispatcher, {table, method});
    std::string operands = emitExpr(target);
    std::vector<std::string> lent;
    std::vector<LentPlace> places;
    size_t returnable = returnableValues.size();
    for (size_t i = 0; i < args.size(); i++) {
        std::string value;
        if (method->placeParams.contains((int32_t)i)) {
            value = coerceWasm(emitLent(args[i], i + 1, method->paramTypes[i], places), typeOf(args[i]), method->paramTypes[i]);
        } else if (i < method->paramTypes.size()) {
            value = emitArgumentOf(args[i], method->paramTypes[i], specViews.memberLooksOnly(table->specName, name, (int32_t)i), lent);
        } else {
            value = emitExpr(args[i]);
        }
        operands += " " + value;
    }
    std::string call = takeBack("(call $" + dispatcher + " " + operands + ")", method->returnType, places);
    return freeLent(wrapCallResult(type, callResult(call, method->returnType, type)), type, lent, returnable);
}

/**
 * Calls the implementer's own function for the box's type id. An id no
 * implementer owns traps: there is no value to invent for it.
 */
std::string WasmCodegen::renderDispatcher(const std::string& name, const IrSpecTable& table, const IrSpecMethod& method) {
    std::string params;
    for (size_t i = 0; i < method.paramTypes.size(); i++) {
        params += cat({" (param $a", str((long long)i), " ", wasmType(method.paramTypes[i]), ")"});
    }
    std::string result = hasFunctionResult(method.returnType) ? cat({" (result ", wasmType(method.returnType), ")"}) : "";
    std::string sb;
    // The answer waits in a local while what the implementer was lent is handed on.
    bool held = false;
    for (const IrSpecImpl& impl : table.impls) {
        const std::string* function = impl.methodFuncs.get(method.name);
        if (function == nullptr) continue;
        auto declared = functionParams.find(*function);
        if (declared == functionParams.end()) {
            fail(table.specName + "." + method.name + " implementation '" + *function + "' is not in the WebAssembly module");
        }
        std::string args = "(i32.load offset=4 (local.get $box))";
        for (size_t i = 0; i < method.paramTypes.size(); i++) {
            const IrType& to = i + 1 < declared->second.size() ? declared->second[i + 1] : method.paramTypes[i];
            args += " " + coerceWasm("(local.get $a" + str((long long)i) + ")", method.paramTypes[i], to);
        }
        std::string call = "(call $" + *function + " " + args + ")";
        auto physical = functionResults.find(*function);
        if (physical == functionResults.end()) failWith(FailureKind::NoSuchElement, "Key " + *function + " is missing in the map.");
        std::string body;
        std::string lent = passOnLent(method, *function, declared->second);
        if (!lent.empty() && hasFunctionResult(method.returnType)) {
            body = "(local.set $result " + coerceWasm(call, physical->second, method.returnType) + ")" + lent + " (return (local.get $result))";
            held = true;
        } else if (hasFunctionResult(method.returnType)) {
            body = "(return " + coerceWasm(call, physical->second, method.returnType) + ")";
        } else if (hasFunctionResult(physical->second)) {
            body = "(drop " + call + ")" + lent + " (return)";
        } else {
            body = call + lent + " (return)";
        }
        sb += "    (if (i32.eq (i32.load (local.get $box)) (i32.const " + str(specTypeId(impl.typeName)) + ")) (then " + body + "))\n";
    }
    std::string head = "  (func $" + name + " (param $box i32)" + params + result + (held ? " (local $result " + wasmType(method.returnType) + ")" : "");
    return head + "\n" + sb + "    unreachable)\n";
}

/** [expr] as a value of [type], converting at an erased or numeric boundary. */
std::string WasmCodegen::emitAs(const IrExpr& expr, const IrType& type) {
    std::string value = emitExpr(expr);
    return coerceWasm(value, typeOf(expr), type);
}

/**
 * `Hash`'s member on a value that carries no user-written one, as an i64: an
 * integer, char or bool is its value, a float its bit pattern, a string its
 * content, and an erased slot its eight bytes. LLVM and the interpreter give
 * the same numbers.
 */
std::string WasmCodegen::emitBuiltinHash(const IrExpr& target) {
    IrType type = typeOf(target);
    std::string value = emitExpr(target);
    if (irIs<IrTypeString>(type)) {
        usesStrHash = true;
        return "(call $__str_hash " + value + ")";
    }
    if (irIs<IrTypeAny>(type)) return value;
    if (irIs<IrTypeDouble>(type) || irIs<IrTypeQuad>(type)) return "(i64.reinterpret_f64 " + value + ")";
    if (irIs<IrTypeFloat>(type)) return "(i64.extend_i32_u (i32.reinterpret_f32 " + value + "))";
    if (wasmType(type) == "i64") return value;
    if (IrTypes::isInteger(type) && !isUnsigned(type)) return "(i64.extend_i32_s " + value + ")";
    return "(i64.extend_i32_u " + value + ")";
}

}  // namespace azora
