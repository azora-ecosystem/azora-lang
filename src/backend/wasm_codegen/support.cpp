// WasmCodegen: support - addresses and pack layouts, locals and temporaries,
// the names a closure captures, string constants, the WebAssembly value types,
// and the nullable representation.
#include "backend/wasm_codegen.h"

#include "backend/wasm_utf8_runtime.h"
#include "base/failure.h"
#include "base/text.h"
#include "ir/mangling.h"

#include <algorithm>

namespace azora {

// An inner array may have been allocated by an erased function even when
// the outer array and its projection have entirely concrete types.
std::string WasmCodegen::arrayStride(const std::string& base, const IrType& element) {
    int32_t width = wasmSize(element);
    if (width != 4) return "(i32.const " + str(width) + ")";
    usesAlloc = true;
    return "(call $__array_stride (local.get " + base + "))";
}

/** Address of `array[index]` or raw `pointer[index]`. */
std::string WasmCodegen::elemAddr(const IrExpr& target, const IrExpr& index, std::string* arrayLocal) {
    int32_t size = wasmSize(elementType(target));
    // A raw pointer is unsafe and carries no bounds to check.
    if (irIs<IrTypePointer>(typeOf(target))) {
        return cat({"(i32.add ", emitExpr(target), " (i32.mul ", emitExpr(index), " (i32.const ", str(size), ")))"});
    }
    // A safe index names one of the array's own elements or traps, as on every
    // other target. The check is one expression, so the array and the index
    // are still evaluated where the source has them, and once; a negative index
    // fails the same unsigned comparison as one past the end.
    std::string base = newTemp("i32");
    if (arrayLocal) *arrayLocal = base;
    std::string at = newTemp("i32");
    return cat({"(block (result i32) ", "(local.set ", base, " ", emitExpr(target), ") ", "(local.set ", at, " ", emitExpr(index),
                ") ", "(if (i32.ge_u (local.get ", at, ") (i32.load (local.get ", base, "))) (then unreachable)) ",
                "(i32.add (i32.add (local.get ", base, ") (i32.const 4)) (i32.mul (local.get ", at, ") ",
                arrayStride(base, elementType(target)), ")))"});
}

/** The stored element type of an array or raw buffer - erased for a generic one. */
IrType WasmCodegen::elementType(const IrExpr& target) {
    IrType type = typeOf(target);
    if (const IrTypeArray* array = irAs<IrTypeArray>(type)) return array->element;
    if (const IrTypePointer* pointer = irAs<IrTypePointer>(type)) return pointer->slot();
    fail("indexed storage must have an element type");
}

/** Address of `target.field`: the pack pointer plus the field's offset. */
std::string WasmCodegen::fieldAddr(const IrExpr& target, const std::string& field) {
    std::string pointer = emitExpr(target);
    return "(i32.add " + pointer + " (i32.const " + str(fieldSlot(target, field).offset) + "))";
}

bool WasmCodegen::isPackTarget(const IrExpr& target) {
    const IrTypeNamed* named = irAs<IrTypeNamed>(typeOf(target));
    return named != nullptr && structs.count(named->name) != 0;
}

WasmCodegen::FieldSlot WasmCodegen::fieldSlot(const IrExpr& target, const std::string& field) {
    IrType type = typeOf(target);
    const IrTypeNamed* named = irAs<IrTypeNamed>(type);
    if (named == nullptr) fail("field '" + field + "' of " + toString(type) + " has no WebAssembly pack layout");
    const FieldSlot* slot = layoutOf(named->name).fields.get(field);
    if (slot == nullptr) fail("pack " + named->name + " has no field '" + field + "'");
    return *slot;
}

/**
 * Each field sits at the next offset aligned to its own width, so erased and
 * 64-bit fields take eight bytes and the rest four. A union's members share
 * offset 0 and its size is its widest member.
 */
const WasmCodegen::PackLayout& WasmCodegen::layoutOf(const std::string& pack) {
    auto found = layouts.find(pack);
    if (found != layouts.end()) return found->second;
    auto fields = structs.find(pack);
    if (fields == structs.end()) fail("no WebAssembly layout for pack '" + pack + "'");
    PackLayout layout;
    int32_t end = 0;
    int32_t alignment = 4;
    for (const IrField& field : *fields->second) {
        int32_t width = wasmSize(field.type);
        int32_t offset = unions.count(pack) ? 0 : alignTo(end, width);
        layout.fields.set(field.name, FieldSlot{offset, field.type});
        end = std::max(end, offset + width);
        alignment = std::max(alignment, width);
    }
    // Every spec sees the same type id and address, held after the pack's fields.
    layout.size = alignTo(end, alignment) + (specTypeIds.count(pack) ? 8 : 0);
    return layouts.emplace(pack, std::move(layout)).first->second;
}

int32_t WasmCodegen::wasmSize(const IrType& type) {
    std::string wasm = wasmType(type);
    if (wasm == "v128") return 16;
    if (wasm == "i64" || wasm == "f64") return 8;
    return 4;
}

int32_t WasmCodegen::wasmAlignment(const IrType& type) { return wasmSize(type); }

// static
int32_t WasmCodegen::alignTo(int32_t value, int32_t alignment) { return (value + alignment - 1) & ~(alignment - 1); }

std::string WasmCodegen::wasmLoad(const IrType& type) { return wasmType(type) + ".load"; }

std::string WasmCodegen::wasmStore(const IrType& type) { return wasmType(type) + ".store"; }

// static
std::string WasmCodegen::wasmAddress(const std::string& base, int32_t offset) {
    if (offset == 0) return "(local.get " + base + ")";
    return "(i32.add (local.get " + base + ") (i32.const " + str(offset) + "))";
}

// -- Locals and temporaries ------------------------------------------------------------

void WasmCodegen::declareLocal(const std::string& name, const IrType& type) {
    localIrTypes.set(name, type);
    if (!params.contains(name)) locals.set(name, wasmType(type));
}

/** A fresh local of WebAssembly type [type], returned as its `$` reference. */
std::string WasmCodegen::newTemp(const std::string& type) {
    std::string name;
    do {
        name = "__t" + str(tempCounter++);
    } while (reservedLocals.contains(name) || params.contains(name) || locals.contains(name));
    locals.set(name, type);
    return "$" + name;
}

/** The address a closure's environment is: a linear-memory pointer. */
IrType WasmCodegen::closureEnvironment() { return make(arena, IrTypePointer{IrTypes::unit(), false}); }

/** Every name [stmts] declare, nested blocks included. */
// static
void WasmCodegen::collectDeclaredNames(const std::vector<IrStmt>& stmts, OrderedSet<std::string>& names) {
    for (const IrStmt& stmt : stmts) {
        switch (stmt.kind()) {
        case IrStmtKind::VarDecl: names.add(cast<IrStmtVarDecl>(stmt).name); break;
        case IrStmtKind::FinDecl: names.add(cast<IrStmtFinDecl>(stmt).name); break;
        case IrStmtKind::LetDecl: names.add(cast<IrStmtLetDecl>(stmt).name); break;
        case IrStmtKind::For: {
            const IrStmtFor& s = cast<IrStmtFor>(stmt);
            names.add(s.counter);
            if (s.indexName) names.add(*s.indexName);
            collectDeclaredNames(s.body, names);
            break;
        }
        case IrStmtKind::ForEach: {
            const IrStmtForEach& s = cast<IrStmtForEach>(stmt);
            names.add(s.elem);
            if (s.indexName) names.add(*s.indexName);
            collectDeclaredNames(s.body, names);
            break;
        }
        case IrStmtKind::If: {
            const IrStmtIf& s = cast<IrStmtIf>(stmt);
            collectDeclaredNames(s.thenBranch, names);
            if (s.elseBranch) collectDeclaredNames(*s.elseBranch, names);
            break;
        }
        case IrStmtKind::Scope: collectDeclaredNames(cast<IrStmtScope>(stmt).body, names); break;
        case IrStmtKind::While: collectDeclaredNames(cast<IrStmtWhile>(stmt).body, names); break;
        case IrStmtKind::Loop: collectDeclaredNames(cast<IrStmtLoop>(stmt).body, names); break;
        case IrStmtKind::When: {
            const IrStmtWhen& s = cast<IrStmtWhen>(stmt);
            for (const IrWhenBranch& branch : s.branches) {
                for (const auto& pattern : branch.patterns) {
                    if (const auto* slot = as<IrExprSlotPattern>(pattern)) {
                        for (const auto& binding : slot->bindings) names.add(binding);
                    }
                }
                collectDeclaredNames(branch.body, names);
            }
            if (s.elseBranch) collectDeclaredNames(*s.elseBranch, names);
            break;
        }
        case IrStmtKind::Try: {
            const IrStmtTry& s = cast<IrStmtTry>(stmt);
            collectDeclaredNames(s.body, names);
            if (s.catchName) names.add(*s.catchName);
            if (s.catchBody) collectDeclaredNames(*s.catchBody, names);
            break;
        }
        case IrStmtKind::Defer: collectDeclaredNames(cast<IrStmtDefer>(stmt).body, names); break;
        case IrStmtKind::Effect: collectDeclaredNames(cast<IrStmtEffect>(stmt).body, names); break;
        default: break;
        }
    }
}

/** Each variable [stmts] read or write, with the type of its first reference, in order. */
// static
void WasmCodegen::collectReferencedVars(const std::vector<IrStmt>& stmts, OrderedSet<std::string>& refs) {
    for (const IrStmt& stmt : stmts) {
        switch (stmt.kind()) {
        case IrStmtKind::VarDecl: collectReferencedVars(cast<IrStmtVarDecl>(stmt).initializer, refs); break;
        case IrStmtKind::FinDecl: collectReferencedVars(cast<IrStmtFinDecl>(stmt).initializer, refs); break;
        case IrStmtKind::LetDecl: collectReferencedVars(cast<IrStmtLetDecl>(stmt).initializer, refs); break;
        case IrStmtKind::Assignment: {
            const IrStmtAssignment& s = cast<IrStmtAssignment>(stmt);
            refs.add(s.name);
            collectReferencedVars(s.value, refs);
            break;
        }
        case IrStmtKind::Exchange: {
            const IrStmtExchange& s = cast<IrStmtExchange>(stmt);
            collectReferencedVars(s.left, refs);
            collectReferencedVars(s.right, refs);
            break;
        }
        case IrStmtKind::IndexAssign: {
            const IrStmtIndexAssign& s = cast<IrStmtIndexAssign>(stmt);
            collectReferencedVars(s.target, refs);
            collectReferencedVars(s.index, refs);
            collectReferencedVars(s.value, refs);
            break;
        }
        case IrStmtKind::MemberAssign: {
            const IrStmtMemberAssign& s = cast<IrStmtMemberAssign>(stmt);
            collectReferencedVars(s.target, refs);
            collectReferencedVars(s.value, refs);
            break;
        }
        case IrStmtKind::Return: {
            const IrStmtReturn& s = cast<IrStmtReturn>(stmt);
            if (s.value) collectReferencedVars(s.value, refs);
            break;
        }
        case IrStmtKind::ExprStmt: collectReferencedVars(cast<IrStmtExprStmt>(stmt).expr, refs); break;
        case IrStmtKind::If: {
            const IrStmtIf& s = cast<IrStmtIf>(stmt);
            collectReferencedVars(s.condition, refs);
            collectReferencedVars(s.thenBranch, refs);
            if (s.elseBranch) collectReferencedVars(*s.elseBranch, refs);
            break;
        }
        case IrStmtKind::Scope: collectReferencedVars(cast<IrStmtScope>(stmt).body, refs); break;
        case IrStmtKind::Assert: {
            const IrStmtAssert& s = cast<IrStmtAssert>(stmt);
            collectReferencedVars(s.condition, refs);
            collectReferencedVars(s.message, refs);
            break;
        }
        case IrStmtKind::Trace: {
            const IrStmtTrace& s = cast<IrStmtTrace>(stmt);
            collectReferencedVars(s.level, refs);
            collectReferencedVars(s.message, refs);
            break;
        }
        case IrStmtKind::While: {
            const IrStmtWhile& s = cast<IrStmtWhile>(stmt);
            collectReferencedVars(s.condition, refs);
            collectReferencedVars(s.body, refs);
            break;
        }
        case IrStmtKind::For: {
            const IrStmtFor& s = cast<IrStmtFor>(stmt);
            collectReferencedVars(s.start, refs);
            collectReferencedVars(s.end, refs);
            if (s.step) collectReferencedVars(s.step, refs);
            collectReferencedVars(s.body, refs);
            break;
        }
        case IrStmtKind::ForEach: {
            const IrStmtForEach& s = cast<IrStmtForEach>(stmt);
            collectReferencedVars(s.iterable, refs);
            collectReferencedVars(s.body, refs);
            break;
        }
        case IrStmtKind::Loop: collectReferencedVars(cast<IrStmtLoop>(stmt).body, refs); break;
        case IrStmtKind::When: {
            const IrStmtWhen& s = cast<IrStmtWhen>(stmt);
            collectReferencedVars(s.scrutinee, refs);
            for (const IrWhenBranch& branch : s.branches) {
                for (const IrExpr& pattern : branch.patterns) collectReferencedVars(pattern, refs);
                collectReferencedVars(branch.body, refs);
            }
            if (s.elseBranch) collectReferencedVars(*s.elseBranch, refs);
            break;
        }
        case IrStmtKind::Throw: collectReferencedVars(cast<IrStmtThrow>(stmt).value, refs); break;
        case IrStmtKind::Try: {
            const IrStmtTry& s = cast<IrStmtTry>(stmt);
            collectReferencedVars(s.body, refs);
            if (s.catchBody) collectReferencedVars(*s.catchBody, refs);
            break;
        }
        case IrStmtKind::Defer: collectReferencedVars(cast<IrStmtDefer>(stmt).body, refs); break;
        case IrStmtKind::Effect: collectReferencedVars(cast<IrStmtEffect>(stmt).body, refs); break;
        case IrStmtKind::Yield: collectReferencedVars(cast<IrStmtYield>(stmt).value, refs); break;
        case IrStmtKind::Break:
        case IrStmtKind::Continue:
        case IrStmtKind::None: break;
        }
    }
}

// static
void WasmCodegen::collectReferencedVars(const IrExpr& expr, OrderedSet<std::string>& refs) {
    switch (expr.kind()) {
    case IrExprKind::Var: {
        const IrExprVar& var = cast<IrExprVar>(expr);
        refs.add(var.name);
        break;
    }
    case IrExprKind::Unary: collectReferencedVars(cast<IrExprUnary>(expr).operand, refs); break;
    case IrExprKind::IncDec: collectReferencedVars(IrExpr(cast<IrExprIncDec>(expr).target), refs); break;
    case IrExprKind::Binary: {
        const IrExprBinary& e = cast<IrExprBinary>(expr);
        collectReferencedVars(e.left, refs);
        collectReferencedVars(e.right, refs);
        break;
    }
    case IrExprKind::Call: {
        const IrExprCall& e = cast<IrExprCall>(expr);
        if (e.receiver) collectReferencedVars(e.receiver, refs);
        for (const IrExpr& arg : e.args) collectReferencedVars(arg, refs);
        break;
    }
    case IrExprKind::ArrayLiteral:
        for (const IrExpr& element : cast<IrExprArrayLiteral>(expr).elements) collectReferencedVars(element, refs);
        break;
    case IrExprKind::MapLit:
        for (const auto& [key, value] : cast<IrExprMapLit>(expr).entries) {
            collectReferencedVars(key, refs);
            collectReferencedVars(value, refs);
        }
        break;
    case IrExprKind::SetLit:
        for (const IrExpr& element : cast<IrExprSetLit>(expr).elements) collectReferencedVars(element, refs);
        break;
    case IrExprKind::Index: {
        const IrExprIndex& e = cast<IrExprIndex>(expr);
        collectReferencedVars(e.target, refs);
        collectReferencedVars(e.index, refs);
        break;
    }
    case IrExprKind::Member: collectReferencedVars(cast<IrExprMember>(expr).target, refs); break;
    case IrExprKind::MethodCall: {
        const IrExprMethodCall& e = cast<IrExprMethodCall>(expr);
        collectReferencedVars(e.target, refs);
        for (const IrExpr& arg : e.args) collectReferencedVars(arg, refs);
        break;
    }
    case IrExprKind::StructCtor:
        for (const IrExpr& arg : cast<IrExprStructCtor>(expr).args) collectReferencedVars(arg, refs);
        break;
    case IrExprKind::StringTemplate:
        for (const IrTemplatePart& part : cast<IrExprStringTemplate>(expr).parts) {
            if (!part.isLiteral) collectReferencedVars(part.expr, refs);
        }
        break;
    case IrExprKind::TupleLit:
        for (const IrExpr& element : cast<IrExprTupleLit>(expr).elements) collectReferencedVars(element, refs);
        break;
    case IrExprKind::VariantLit:
        for (const IrExpr& element : cast<IrExprVariantLit>(expr).elements) collectReferencedVars(element, refs);
        break;
    case IrExprKind::TupleAccess: collectReferencedVars(cast<IrExprTupleAccess>(expr).target, refs); break;
    case IrExprKind::CatchExpr: {
        const IrExprCatchExpr& e = cast<IrExprCatchExpr>(expr);
        collectReferencedVars(e.expr, refs);
        collectReferencedVars(e.fallback, refs);
        break;
    }
    case IrExprKind::IfExpr: {
        const IrExprIfExpr& e = cast<IrExprIfExpr>(expr);
        collectReferencedVars(e.condition, refs);
        collectReferencedVars(e.thenExpr, refs);
        collectReferencedVars(e.elseExpr, refs);
        break;
    }
    case IrExprKind::NumCast: collectReferencedVars(cast<IrExprNumCast>(expr).value, refs); break;
    case IrExprKind::EnumToString: collectReferencedVars(cast<IrExprEnumToString>(expr).value, refs); break;
    case IrExprKind::Await: collectReferencedVars(cast<IrExprAwait>(expr).value, refs); break;
    case IrExprKind::Spread: collectReferencedVars(cast<IrExprSpread>(expr).array, refs); break;
    case IrExprKind::Lambda: {
        // What a closure inside this one captures, this one captures for it.
        const IrExprLambda& e = cast<IrExprLambda>(expr);
        OrderedSet<std::string> bound;
        for (const IrParam& p : e.params) bound.add(p.first);
        collectDeclaredNames(e.body, bound);
        OrderedSet<std::string> inner;
        collectReferencedVars(e.body, inner);
        for (const std::string& name : inner.items) {
            if (!bound.contains(name)) refs.add(name);
        }
        break;
    }
    case IrExprKind::None:
    case IrExprKind::UnitLiteral:
    case IrExprKind::IntLiteral:
    case IrExprKind::DoubleLiteral:
    case IrExprKind::StringLiteral:
    case IrExprKind::EnumLiteral:
    case IrExprKind::BoolLiteral:
    case IrExprKind::CharLiteral:
    case IrExprKind::SlotPattern: break;
    }
}

std::string WasmCodegen::breakTarget(const std::optional<std::string>& label) {
    if (label) {
        auto target = labelTargets.find(*label);
        if (target == labelTargets.end()) failWith(FailureKind::NullPointer, "");
        return target->second.first;
    }
    if (loopStack.empty()) failWith(FailureKind::NoSuchElement, "List is empty.");
    return loopStack.back().first;
}

std::string WasmCodegen::continueTarget(const std::optional<std::string>& label) {
    if (label) {
        auto target = labelTargets.find(*label);
        if (target == labelTargets.end()) failWith(FailureKind::NullPointer, "");
        return target->second.second;
    }
    if (loopStack.empty()) failWith(FailureKind::NoSuchElement, "List is empty.");
    return loopStack.back().second;
}

// -- Strings and data ------------------------------------------------------------------

/** The offset of the constant [s] in the data segment, laid out the first time it is asked for. */
int32_t WasmCodegen::internString(const std::string& s) {
    if (const int32_t* offset = stringConsts.get(s)) return *offset;
    int32_t offset = align4(constCursor);
    constCursor = offset + 4 + (int32_t)utf8BytesReplacingLoneSurrogates(s).size();
    stringConsts.set(s, offset);
    return offset;
}

namespace {

void appendHexByte(std::string& out, uint32_t value) {
    static const char digits[] = "0123456789abcdef";
    out += '\\';
    out += digits[(value >> 4) & 0xF];
    out += digits[value & 0xF];
}

}  // namespace

/** Encodes a length-prefixed string as a WAT data string (`\HH` escapes). */
// static
std::string WasmCodegen::dataBytes(const std::string& s) {
    std::string bytes = utf8BytesReplacingLoneSurrogates(s);
    std::string sb;
    uint32_t len = (uint32_t)bytes.size();
    for (int i = 0; i < 4; i++) appendHexByte(sb, (len >> (i * 8)) & 0xFF);
    for (char b : bytes) {
        uint32_t v = (uint32_t)(unsigned char)b;
        if (v >= 0x20 && v <= 0x7E && v != '"' && v != '\\') {
            sb += (char)v;
        } else {
            appendHexByte(sb, v);
        }
    }
    return sb;
}

// static
int32_t WasmCodegen::align4(int32_t n) { return (n + 3) & ~3; }

// -- Bridges ---------------------------------------------------------------------------

namespace {

/** Whether [extern_] takes [arity] `Double`s and returns a `Double`. */
bool takesDoubles(const IrTopLevelExtern& extern_, size_t arity) {
    if (extern_.params.size() != arity) return false;
    if (!irIs<IrTypeDouble>(extern_.returnType)) return false;
    for (const IrParam& param : extern_.params) {
        if (!irIs<IrTypeDouble>(param.second)) return false;
    }
    return true;
}

}  // namespace

/**
 * The correctly rounded routine a `bridge func` maps to: `sin`, `cos`, `tan`,
 * `asin`, `acos`, `atan`, `atan2`, `sinh`, `cosh`, `tanh`, `exp`, `exp2`,
 * `log`, `log2`, `log10`, `powr` (or `pow`), `cbrt` and `hypot`, `scope vha`'s
 * included, run the routine every backend runs (backend/rounded_math.h).
 */
// static
std::optional<RoundedMath::Function> WasmCodegen::wasmRoundedMathFor(const IrTopLevelExtern& extern_) {
    std::optional<RoundedMath::Function> function = RoundedMath::named(unscopedName(extern_.name));
    if (!function || !takesDoubles(extern_, (size_t)RoundedMath::arity(*function))) return std::nullopt;
    return function;
}

/**
 * The WebAssembly float instruction a `bridge func` stands for, or none when it
 * has no native equivalent. Only the operations WebAssembly implements directly
 * are listed; the transcendentals have no opcode.
 */
// static
std::optional<std::string> WasmCodegen::wasmFloatOpFor(const IrTopLevelExtern& extern_) {
    std::string last = unscopedName(extern_.name);
    std::string op;
    if (last == "sqrt") {
        op = "f64.sqrt";
    } else if (last == "fabs" || last == "abs") {
        op = "f64.abs";
    } else if (last == "floor") {
        op = "f64.floor";
    } else if (last == "ceil") {
        op = "f64.ceil";
    } else if (last == "trunc") {
        op = "f64.trunc";
    } else if (last == "round") {
        op = "f64.nearest";
    } else if (last == "fmin") {
        op = "f64.min";
    } else if (last == "fmax") {
        op = "f64.max";
    } else {
        return std::nullopt;
    }
    size_t arity = op == "f64.min" || op == "f64.max" ? 2 : 1;
    if (!takesDoubles(extern_, arity)) return std::nullopt;
    return op;
}

/** Unit is erased from the return ABI; Nothing has no return edge at all. */
// static
bool WasmCodegen::hasFunctionResult(const IrType& type) { return !irIs<IrTypeUnit>(type) && !irIs<IrTypeNothing>(type); }

// -- Nullable values -------------------------------------------------------------------
//
// A `T?` whose `T` is a reference (a string, pack, array, tuple, closure, enum,
// pointer) is that address, and null is address 0. Every other `T?` - a
// number, a `Bool`, a `Char`, an erased `V?` - is a `v128` holding the value's
// erased bits in lane 0 and 1 in lane 1 when it holds a value. Null is all
// zero. A concrete `Int?` and an erased `V?` share the form, as they do on
// LLVM.

/** What a nullable holds when it holds something; `T??` is `T?`. */
// static
IrType WasmCodegen::nullableInner(const IrTypeNullable& type) { return IrTypes::optionalInner(type); }

/** True for a nullable that carries a presence flag beside its value's bits. */
// static
bool WasmCodegen::isFlagged(const IrType& type) {
    const IrTypeNullable* nullable = irAs<IrTypeNullable>(type);
    return nullable != nullptr && !hasNullNiche(nullableInner(*nullable));
}

/** True when no present value of [type] is address 0. */
// static
bool WasmCodegen::hasNullNiche(const IrType& type) { return IrTypes::hasNullNiche(type); }

/** True when a value of [type] can be null: a nullable, an erased value or an address. */
// static
bool WasmCodegen::mayBeNull(const IrType& type) { return irIs<IrTypeNullable>(type) || irIs<IrTypeAny>(type) || hasNullNiche(type); }

/** The zero value of [type]; for a nullable, its null. */
std::string WasmCodegen::wasmZero(const IrType& type) {
    std::string wasm = wasmType(type);
    if (wasm == "v128") return WASM_ABSENT;
    return "(" + wasm + ".const 0)";
}

/** A flagged nullable holding the erased [bits]. */
// static
std::string WasmCodegen::presentNullable(const std::string& bits) {
    return "(i64x2.replace_lane 1 (i64x2.splat " + bits + ") (i64.const 1))";
}

/** 1 when the flagged nullable [value] holds something, else 0. */
// static
std::string WasmCodegen::presenceOf(const std::string& value) { return "(i32.wrap_i64 (i64x2.extract_lane 1 " + value + "))"; }

/** The erased bits a flagged nullable [value] holds; zero when it holds nothing. */
// static
std::string WasmCodegen::heldBits(const std::string& value) { return "(i64x2.extract_lane 0 " + value + ")"; }

/** True for the `null` literal, which IR spells as the erased name `__null`. */
// static
bool WasmCodegen::isNullLiteral(const IrExpr& expr) {
    const IrExprVar* var = as<IrExprVar>(expr);
    return var != nullptr && var->name == "__null";
}

/** True for `String?`: the text's address, or 0. */
// static
bool WasmCodegen::isNullableText(const IrType& type) {
    const IrTypeNullable* nullable = irAs<IrTypeNullable>(type);
    return nullable != nullptr && irIs<IrTypeString>(nullableInner(*nullable));
}

/** Whether two texts are the same, by content. With [nullable] either may be null, which equals only null. */
std::string WasmCodegen::textEq(const std::string& left, const std::string& right, bool nullable) {
    usesStrEq = true;
    if (nullable) usesNullableStrEq = true;
    return cat({nullable ? "(call $__nullable_str_eq " : "(call $__str_eq ", left, " ", right, ")"});
}

/**
 * How far apart elements of [type] sit in an array. A declared signature may
 * still name a type parameter (`Array<T>`); erased code holds it in an
 * eight-byte slot, as it holds `Any`.
 */
int32_t WasmCodegen::sharedWidth(const IrType& type) {
    const IrTypeNamed* named = irAs<IrTypeNamed>(type);
    if (named != nullptr && !declaredTypeNames.count(named->name)) return WASM_ERASED_SLOT_BYTES;
    return wasmSize(type);
}

/** Runs [convert] for argument [index] of a call to [callee]. */
std::string WasmCodegen::asArgument(const std::string& callee, int32_t index, const std::function<std::string()>& convert) {
    bool saved = lengthOnlyArgument;
    lengthOnlyArgument = !elementReads.readsElements(callee, index);
    struct Restore {
        bool& flag;
        bool value;
        ~Restore() { flag = value; }
    } restore{lengthOnlyArgument, saved};
    return convert();
}

/**
 * An array or a buffer is shared in place, so whoever reads it must agree on
 * how far apart its elements are. Erased code reads `Array<T>` in eight-byte
 * slots, where an `Array<Int>` or an `Array<String>` keeps its elements four
 * bytes apart. GENERICS_DIP §21.2 requires such a call to be specialized;
 * until the compiler specializes it, the program is rejected here rather than
 * miscompiled.
 */
void WasmCodegen::checkSharedElements(const IrType& from, const IrType& to) {
    if (!lengthOnlyArgument && !IrTypes::sameTupleSlots(from, to)) {
        fail("WebAssembly cannot share " + shown(from) + " as " + shown(to) + " yet: one keeps a flag beside an optional part " +
             "where the other has none; generic code is not specialized for " + shown(from) + " (GENERICS_DIP §21.2)");
    }
    const IrTypeArray* fromArray = irAs<IrTypeArray>(from);
    const IrTypeArray* toArray = irAs<IrTypeArray>(to);
    if (fromArray == nullptr || toArray == nullptr || lengthOnlyArgument) return;
    const IrType& held = fromArray->element;
    int32_t heldWidth = sharedWidth(held);
    int32_t readWidth = sharedWidth(toArray->element);
    if (heldWidth != readWidth) {
        fail("WebAssembly cannot share " + shown(from) + " as " + shown(to) + " yet: its elements are " + str(heldWidth) +
             " bytes apart where this code reads " + str(readWidth) + "; generic code is not specialized for " + shown(held) +
             " (GENERICS_DIP §21.2)");
    }
}

/**
 * Converts at a nullable's boundary: wrapping a value, unwrapping one the
 * checker has proven present, and passing between the flagged and the address
 * forms (an erased `V?` returned as a concrete `String?`). Null crosses as null
 * in every direction.
 */
std::optional<std::string> WasmCodegen::coerceNullable(const std::string& value, const IrType& from, const IrType& to) {
    bool fromFlagged = isFlagged(from);
    bool toFlagged = isFlagged(to);
    if (!fromFlagged && !toFlagged) return std::nullopt;
    if (toFlagged) {
        IrType inner = nullableInner(irCast<IrTypeNullable>(to));
        if (fromFlagged) {
            IrType held = nullableInner(irCast<IrTypeNullable>(from));
            // An erased `T?` whose `T` is itself an optional (`Int?`): what it holds is that optional's cell.
            if (irIs<IrTypeAny>(held) && IrTypes::optionalInCell(irCast<IrTypeNullable>(to).inner)) return readOptionalCell(heldBits(value), to);
            if (irIs<IrTypeAny>(inner) && IrTypes::optionalInCell(irCast<IrTypeNullable>(from).inner)) {
                std::string t = newTemp("v128");
                std::string optional = "(local.get " + t + ")";
                return "(block (result v128) (local.set " + t + " " + value + ") (if (result v128) " + presenceOf(optional) + " (then " +
                       presentNullable(makeOptionalCell(optional, from)) + ") (else " + WASM_ABSENT + ")))";
            }
            // The bits are a cell's address: the erased `T?` and the optional each have a cell of their own.
            if (irIs<IrTypeAny>(held) && wideOptional(to)) return keepWide(copyWide(value, to), to);
            if (irIs<IrTypeAny>(inner) && wideOptional(from)) return cat({"(call $", optionalCell(from), "copy ", value, ")"});
            // Erased and concrete code agree on the bits; only a change of
            // number (`Int?` to `Long?`) converts what is held.
            if (irEquals(held, inner) || irIs<IrTypeAny>(held) || irIs<IrTypeAny>(inner)) return value;
            std::string t = newTemp("v128");
            std::string converted =
                presentNullable(erase(coerceWasm(unerase(heldBits("(local.get " + t + ")"), held), held, inner), inner));
            return keepWide("(block (result v128) (local.set " + t + " " + value + ") (if (result v128) " +
                            presenceOf("(local.get " + t + ")") + " (then " + converted + ") (else " + WASM_ABSENT + ")))", to);
        }
        if (const IrTypeNullable* nullable = irAs<IrTypeNullable>(from)) {
            // An address-form nullable (`String?`) entering an erased `V?`.
            std::string scalar = wasmType(from);
            std::string t = newTemp(scalar);
            std::string address = "(local.get " + t + ")";
            std::string present = presentNullable(erase(address, nullableInner(*nullable)));
            return "(block (result v128) (local.set " + t + " " + value + ") " + "(if (result v128) (" + scalar + ".ne " + address +
                   " (" + scalar + ".const 0)) " + "(then " + present + ") (else " + WASM_ABSENT + ")))";
        }
        if (irIs<IrTypeAny>(from) && value == WASM_NULL) return std::string(WASM_ABSENT);
        if (irIs<IrTypeAny>(from) && IrTypes::optionalInCell(to)) return readOptionalCell(value, to);
        return keepWide(presentNullable(erase(coerceWasm(value, from, inner), inner)), to);
    }
    IrType inner = nullableInner(irCast<IrTypeNullable>(from));
    std::string held = unerase(heldBits(value), inner);
    // A null's bits are zero, which is an address-form nullable's null.
    if (const IrTypeNullable* nullable = irAs<IrTypeNullable>(to)) return coerceWasm(held, inner, nullableInner(*nullable));
    if (irIs<IrTypeAny>(to) && IrTypes::optionalInCell(from)) return makeOptionalCell(value, from);
    if (irIs<IrTypeAny>(to)) {
        fail("WebAssembly cannot pass " + toString(from) +
             " through an erased slot yet: its null needs a flag the eight-byte slot has no room for");
    }
    // Proven present by the checker (a narrowed `x`): what it holds.
    return coerceWasm(held, inner, to);
}

// Each evaluation site owns at most one temporary cell in this invocation.
// Evaluate the new value before retiring the old one (x = f(x)). An escaping
// value gets its own copy, so neither re-entry nor a loop invalidates it.
std::string WasmCodegen::keepWide(const std::string& value, const IrType& type) {
    if (const auto* task = irAs<IrTypeTask>(type)) return keepWide(value, task->result);
    if (!wideOptional(type)) return value;
    std::string owner = newTemp("v128");
    wideOwners.push_back(owner);
    return cat({"(local.tee ", owner, " (call $", optionalCell(type), "replace (local.get ", owner, ") ", value, "))"});
}

std::string WasmCodegen::copyWide(const std::string& value, const IrType& type) {
    if (const auto* task = irAs<IrTypeTask>(type)) return copyWide(value, task->result);
    if (!wideOptional(type)) return value;
    return cat({"(call $", optionalCell(type), "copy ", value, ")"});
}

std::string WasmCodegen::storeWide(const std::string& address, const std::string& value) {
    usesAlloc = usesWide = usesWideOptionalCell = true;
    return cat({"(call $__wide_optional_store ", address, " ", value, ")"});
}

/** The optional of [type] an erased slot holding [slot] holds: null, or what its cell does. */
std::string WasmCodegen::readOptionalCell(const std::string& slot, const IrType& type) {
    return keepWide(cat({"(call $", optionalCell(type), "read ", slot, ")"}), type);
}

/** The optional [value] of [type] as an erased slot holds it: 0, or the address of a new cell. */
std::string WasmCodegen::makeOptionalCell(const std::string& value, const IrType& type) {
    return cat({"(call $", optionalCell(type), "cell ", value, ")"});
}

/** What the names of the two runtime functions for the cell of an optional of [type] begin with. */
std::string WasmCodegen::optionalCell(const IrType& type) {
    usesAlloc = true;
    if (!wideOptional(type)) {
        usesOptionalCell = true;
        return "__optional_";
    }
    usesWide = true;
    usesWideOptionalCell = true;
    return "__wide_optional_";
}

/** The WebAssembly value type a value of [type] is held in. */
// static
std::string WasmCodegen::wasmType(const IrType& type) {
    // 128 bits: a `v128` holding the low half in lane 0 and the high in lane 1.
    if (irEquals(type, IrTypes::cent()) || irEquals(type, IrTypes::ucent())) return "v128";
    // A SIMD vector is one; WebAssembly's are 128 bits wide, and no wider one compiles for it.
    if (const IrTypeVector* vector = irAs<IrTypeVector>(type)) {
        if (vector->lanes * IrTypes::laneBytes(type) != 16) {
            fail(std::string("WebAssembly's SIMD is 128 bits wide, so a ") + vector->name +
                 " (256 bits) does not compile for it; write two 128-bit vectors");
        }
        return "v128";
    }
    if (irEquals(type, IrTypes::longType()) || irEquals(type, IrTypes::ulongType()) || irIs<IrTypeISize>(type) ||
        irIs<IrTypeUSize>(type)) {
        return "i64";
    }
    // An erased generic value is eight bytes, like LLVM's pointer-sized slot,
    // so any value's bits fit; see coerceWasm for crossing into and out of it.
    if (irIs<IrTypeAny>(type)) return "i64";
    if (irIs<IrTypeDouble>(type) || irIs<IrTypeQuad>(type)) return "f64";
    if (irIs<IrTypeFloat>(type)) return "f32";
    if (const IrTypeTask* task = irAs<IrTypeTask>(type)) return wasmType(task->result);
    // A nullable whose value is a reference is that address, null being address
    // 0. Any other - a number, a `Bool`, an erased `V?` - is a `v128`: the
    // erased bits in lane 0 and whether it holds a value in lane 1, since `0`,
    // `false` and `0.0` are values (see coerceNullable).
    if (const IrTypeNullable* nullable = irAs<IrTypeNullable>(type)) {
        return isFlagged(type) ? "v128" : wasmType(nullableInner(*nullable));
    }
    return "i32";
}

/** Numeric instruction prefix for arithmetic on values of [type]. */
// static
std::string WasmCodegen::numPrefix(const IrType& type) { return wasmType(type); }

// static
bool WasmCodegen::isUnsigned(const IrType& type) {
    return irEquals(type, IrTypes::uintType()) || irEquals(type, IrTypes::ubyteType()) || irEquals(type, IrTypes::ushortType()) ||
           irEquals(type, IrTypes::ulongType()) || irEquals(type, IrTypes::ucent()) || irIs<IrTypeUSize>(type) ||
           irIs<IrTypeChar>(type);
}

void WasmCodegen::line(const std::string& text) {
    for (int32_t i = 0; i < indent; i++) out += "  ";
    out += text;
    out += "\n";
}

// -- The string runtime ----------------------------------------------------------------

/** The code-point string runtime, which allocates. */
void WasmCodegen::useUtf8() {
    usesUtf8 = true;
    usesAlloc = true;
}

/** WebAssembly definitions of the referenced string bridges, over the UTF-8 runtime. */
std::string WasmCodegen::wasmStringIntrinsics() {
    std::string sb;
    for (const auto& [name, definition] : WasmUtf8Runtime::bridges()) {
        const auto& [signature, body] = definition;
        const OrderedSet<std::string>* symbols = neededIntrinsics.get(name);
        if (symbols == nullptr) continue;
        for (const std::string& symbol : *symbols) sb += "  (func $" + symbol + " " + signature + "\n    " + body + ")\n";
    }
    return sb;
}

/** The runtime type id of the spec implementer [typeName]; fails as a missing map key does. */
int32_t WasmCodegen::specTypeId(const std::string& typeName) {
    auto id = specTypeIds.find(typeName);
    if (id == specTypeIds.end()) failWith(FailureKind::NoSuchElement, "Key " + typeName + " is missing in the map.");
    return id->second;
}

}  // namespace azora
