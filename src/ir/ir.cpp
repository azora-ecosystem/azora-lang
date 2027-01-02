// The typed IR beyond IrType: operator names, typeOf(), the Azora IR printer
// (prettyPrint), the debugging tree (dumpTree), and the canonical dumps.
#include "ir/ir.h"

#include "base/dump.h"
#include "base/failure.h"
#include "base/numbers.h"
#include "base/text.h"
#include "semantic/symbol_table.h"

namespace azora {

const char* name(IrBinaryOp op) {
    switch (op) {
        case IrBinaryOp::ADD: return "ADD";
        case IrBinaryOp::SUB: return "SUB";
        case IrBinaryOp::MUL: return "MUL";
        case IrBinaryOp::DIV: return "DIV";
        case IrBinaryOp::MOD: return "MOD";
        case IrBinaryOp::EQ: return "EQ";
        case IrBinaryOp::NEQ: return "NEQ";
        case IrBinaryOp::LT: return "LT";
        case IrBinaryOp::LTE: return "LTE";
        case IrBinaryOp::GT: return "GT";
        case IrBinaryOp::GTE: return "GTE";
        case IrBinaryOp::AND: return "AND";
        case IrBinaryOp::OR: return "OR";
        case IrBinaryOp::BIT_AND: return "BIT_AND";
        case IrBinaryOp::BIT_OR: return "BIT_OR";
        case IrBinaryOp::BIT_XOR: return "BIT_XOR";
        case IrBinaryOp::SHL: return "SHL";
        case IrBinaryOp::SHR: return "SHR";
        case IrBinaryOp::USHR: return "USHR";
    }
    return "";
}

const char* name(IrUnaryOp op) {
    switch (op) {
        case IrUnaryOp::NEG: return "NEG";
        case IrUnaryOp::NOT: return "NOT";
        case IrUnaryOp::BIT_NOT: return "BIT_NOT";
    }
    return "";
}

const char* name(ReactiveLifetime lifetime) {
    switch (lifetime) {
        case ReactiveLifetime::REMEMBER: return "REMEMBER";
        case ReactiveLifetime::RETAIN: return "RETAIN";
        case ReactiveLifetime::PRESERVE: return "PRESERVE";
    }
    return "";
}

const char* spelling(ReactiveLifetime lifetime) {
    switch (lifetime) {
        case ReactiveLifetime::REMEMBER: return "remember";
        case ReactiveLifetime::RETAIN: return "retain";
        case ReactiveLifetime::PRESERVE: return "preserve";
    }
    return "";
}

const char* kindName(IrExprKind kind) {
    static const char* const names[] = {
        "null",
        "IrExpr.UnitLiteral",
        "IrExpr.IntLiteral",
        "IrExpr.DoubleLiteral",
        "IrExpr.StringLiteral",
        "IrExpr.EnumLiteral",
        "IrExpr.BoolLiteral",
        "IrExpr.CharLiteral",
        "IrExpr.Var",
        "IrExpr.Binary",
        "IrExpr.Unary",
        "IrExpr.IncDec",
        "IrExpr.Call",
        "IrExpr.ArrayLiteral",
        "IrExpr.MapLit",
        "IrExpr.SetLit",
        "IrExpr.Index",
        "IrExpr.Member",
        "IrExpr.MethodCall",
        "IrExpr.StructCtor",
        "IrExpr.StringTemplate",
        "IrExpr.TupleLit",
        "IrExpr.VariantLit",
        "IrExpr.TupleAccess",
        "IrExpr.CatchExpr",
        "IrExpr.IfExpr",
        "IrExpr.NumCast",
        "IrExpr.EnumToString",
        "IrExpr.Lambda",
        "IrExpr.SlotPattern",
        "IrExpr.Await",
        "IrExpr.Spread",
    };
    return names[(size_t)kind];
}

const char* kindName(IrStmtKind kind) {
    static const char* const names[] = {
        "null",
        "IrStmt.Exchange",
        "IrStmt.VarDecl",
        "IrStmt.FinDecl",
        "IrStmt.LetDecl",
        "IrStmt.Assignment",
        "IrStmt.IndexAssign",
        "IrStmt.MemberAssign",
        "IrStmt.Return",
        "IrStmt.ExprStmt",
        "IrStmt.If",
        "IrStmt.Scope",
        "IrStmt.Assert",
        "IrStmt.Trace",
        "IrStmt.While",
        "IrStmt.For",
        "IrStmt.Loop",
        "IrStmt.Break",
        "IrStmt.Continue",
        "IrStmt.When",
        "IrStmt.Throw",
        "IrStmt.Try",
        "IrStmt.Defer",
        "IrStmt.Effect",
        "IrStmt.Yield",
        "IrStmt.ForEach",
    };
    return names[(size_t)kind];
}

const char* kindName(IrTopLevelKind kind) {
    static const char* const names[] = {
        "null", "IrTopLevel.Global", "IrTopLevel.Func", "IrTopLevel.Enum", "IrTopLevel.Test", "IrTopLevel.Struct", "IrTopLevel.Extern",
    };
    return names[(size_t)kind];
}

// -- Construction ----------------------------------------------------------------------------

IrExpr irUnit() {
    static IrExprUnitLiteral unit;
    return IrExpr(&unit);
}

IrExprEnumLiteral* irEnumLiteral(Arena& arena, std::string enumName, std::string variant) {
    IrTypeNamed named;
    named.name = enumName;
    IrType type = make(arena, std::move(named));
    return make(arena, IrExprEnumLiteral{std::move(enumName), std::move(variant), type});
}

IrStmtTrace* irTrace(Arena& arena, IrExpr level, IrExpr message, std::vector<std::string> variants, bool direct) {
    return make(arena, IrStmtTrace{level, message, std::move(variants), direct, !direct, level});
}

IrStmtExchange* irExchange(Arena& arena, IrExpr left, IrExpr right) {
    if (!irEquals(typeOf(left), typeOf(right))) failArgument("exchange locations must have the same type");
    auto location = [](const IrExpr& e) { return is<IrExprVar>(e) || is<IrExprMember>(e) || is<IrExprIndex>(e); };
    if (!location(left) || !location(right)) failArgument("exchange requires variable, field, or array-element locations");
    return make(arena, IrStmtExchange{left, right});
}

const IrVariantPayload* IrVariantShape::payload(const IrExprStructCtor& built, size_t index) const {
    const IrExprStringLiteral* tag = built.args.empty() ? nullptr : as<IrExprStringLiteral>(built.args[0]);
    if (!tag || index == 0) return nullptr;
    for (const IrVariantCase& known : cases) {
        if (known.name == tag->value) return index <= known.payloads.size() ? &known.payloads[index - 1] : nullptr;
    }
    return nullptr;
}

IrType typeOf(const IrExpr& expr) {
    switch (expr.kind()) {
        case IrExprKind::None: return IrType{};
        case IrExprKind::UnitLiteral: return IrTypes::unit();
        case IrExprKind::IntLiteral: return cast<IrExprIntLiteral>(expr).type;
        case IrExprKind::DoubleLiteral: return cast<IrExprDoubleLiteral>(expr).type;
        case IrExprKind::StringLiteral: return IrTypes::string();
        case IrExprKind::EnumLiteral: return cast<IrExprEnumLiteral>(expr).type_;
        case IrExprKind::BoolLiteral: return IrTypes::boolean();
        case IrExprKind::CharLiteral: return IrTypes::charType();
        case IrExprKind::Var: return cast<IrExprVar>(expr).type;
        case IrExprKind::Binary: return cast<IrExprBinary>(expr).type;
        case IrExprKind::Unary: return cast<IrExprUnary>(expr).type;
        case IrExprKind::IncDec: return cast<IrExprIncDec>(expr).target->type;
        case IrExprKind::Call: return cast<IrExprCall>(expr).type;
        case IrExprKind::ArrayLiteral: return cast<IrExprArrayLiteral>(expr).type;
        case IrExprKind::MapLit: return cast<IrExprMapLit>(expr).type;
        case IrExprKind::SetLit: return cast<IrExprSetLit>(expr).type;
        case IrExprKind::Index: return cast<IrExprIndex>(expr).type;
        case IrExprKind::Member: return cast<IrExprMember>(expr).type;
        case IrExprKind::MethodCall: return cast<IrExprMethodCall>(expr).type;
        case IrExprKind::StructCtor: return cast<IrExprStructCtor>(expr).type;
        case IrExprKind::StringTemplate: return IrTypes::string();
        case IrExprKind::TupleLit: return cast<IrExprTupleLit>(expr).type;
        case IrExprKind::VariantLit: return cast<IrExprVariantLit>(expr).type;
        case IrExprKind::TupleAccess: return cast<IrExprTupleAccess>(expr).type;
        case IrExprKind::CatchExpr: return cast<IrExprCatchExpr>(expr).type;
        case IrExprKind::IfExpr: return cast<IrExprIfExpr>(expr).type;
        case IrExprKind::NumCast: return cast<IrExprNumCast>(expr).type;
        case IrExprKind::EnumToString: return IrTypes::string();
        case IrExprKind::Lambda: return cast<IrExprLambda>(expr).type;
        case IrExprKind::SlotPattern: return IrTypes::boolean();
        case IrExprKind::Await: return cast<IrExprAwait>(expr).type;
        case IrExprKind::Spread: return IrTypes::any();
    }
    return IrType{};
}

// -- Equality --------------------------------------------------------------------------------

namespace {

bool doubleEquals(double a, double b) {
    // Doubles compare by bits: NaN equals NaN, 0.0 is not -0.0.
    return doubleBits(a) == doubleBits(b) || (a != a && b != b);
}

bool typesEqual(const std::vector<IrType>& a, const std::vector<IrType>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++) {
        if (!irEquals(a[i], b[i])) return false;
    }
    return true;
}

bool exprsEqual(const std::vector<IrExpr>& a, const std::vector<IrExpr>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++) {
        if (!irExprEquals(a[i], b[i])) return false;
    }
    return true;
}

bool stmtsEqual(const std::vector<IrStmt>& a, const std::vector<IrStmt>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++) {
        if (!irStmtEquals(a[i], b[i])) return false;
    }
    return true;
}

bool optStmtsEqual(const std::optional<std::vector<IrStmt>>& a, const std::optional<std::vector<IrStmt>>& b) {
    if ((bool)a != (bool)b) return false;
    return !a || stmtsEqual(*a, *b);
}

bool paramsEqual(const std::vector<IrParam>& a, const std::vector<IrParam>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++) {
        if (a[i].first != b[i].first || !irEquals(a[i].second, b[i].second)) return false;
    }
    return true;
}

bool setsEqual(const OrderedSet<std::string>& a, const OrderedSet<std::string>& b) {
    if (a.size() != b.size()) return false;
    for (const std::string& s : a) {
        if (!b.contains(s)) return false;
    }
    return true;
}

}  // namespace

bool irExprEquals(const IrExpr& a, const IrExpr& b) {
    if (a.kind() != b.kind()) return false;
    switch (a.kind()) {
        case IrExprKind::None:
        case IrExprKind::UnitLiteral:
            return true;
        case IrExprKind::IntLiteral: {
            const IrExprIntLiteral &x = cast<IrExprIntLiteral>(a), &y = cast<IrExprIntLiteral>(b);
            return x.value == y.value && irEquals(x.type, y.type) && x.text == y.text;
        }
        case IrExprKind::DoubleLiteral: {
            const IrExprDoubleLiteral &x = cast<IrExprDoubleLiteral>(a), &y = cast<IrExprDoubleLiteral>(b);
            return doubleEquals(x.value, y.value) && irEquals(x.type, y.type) && x.text == y.text;
        }
        case IrExprKind::StringLiteral: return cast<IrExprStringLiteral>(a).value == cast<IrExprStringLiteral>(b).value;
        case IrExprKind::EnumLiteral: {
            const IrExprEnumLiteral &x = cast<IrExprEnumLiteral>(a), &y = cast<IrExprEnumLiteral>(b);
            return x.enumName == y.enumName && x.variant == y.variant;
        }
        case IrExprKind::BoolLiteral: return cast<IrExprBoolLiteral>(a).value == cast<IrExprBoolLiteral>(b).value;
        case IrExprKind::CharLiteral: return cast<IrExprCharLiteral>(a).value == cast<IrExprCharLiteral>(b).value;
        case IrExprKind::Var: {
            const IrExprVar &x = cast<IrExprVar>(a), &y = cast<IrExprVar>(b);
            return x.name == y.name && irEquals(x.type, y.type);
        }
        case IrExprKind::Binary: {
            const IrExprBinary &x = cast<IrExprBinary>(a), &y = cast<IrExprBinary>(b);
            return irExprEquals(x.left, y.left) && x.op == y.op && irExprEquals(x.right, y.right) && irEquals(x.type, y.type);
        }
        case IrExprKind::Unary: {
            const IrExprUnary &x = cast<IrExprUnary>(a), &y = cast<IrExprUnary>(b);
            return x.op == y.op && irExprEquals(x.operand, y.operand) && irEquals(x.type, y.type);
        }
        case IrExprKind::IncDec: {
            const IrExprIncDec &x = cast<IrExprIncDec>(a), &y = cast<IrExprIncDec>(b);
            return irExprEquals(IrExpr(x.target), IrExpr(y.target)) && x.delta == y.delta && x.prefix == y.prefix;
        }
        case IrExprKind::Call: {
            const IrExprCall &x = cast<IrExprCall>(a), &y = cast<IrExprCall>(b);
            return x.name == y.name && exprsEqual(x.args, y.args) && irEquals(x.type, y.type) && irExprEquals(x.receiver, y.receiver);
        }
        case IrExprKind::ArrayLiteral: {
            const IrExprArrayLiteral &x = cast<IrExprArrayLiteral>(a), &y = cast<IrExprArrayLiteral>(b);
            return exprsEqual(x.elements, y.elements) && irEquals(x.type, y.type);
        }
        case IrExprKind::MapLit: {
            const IrExprMapLit &x = cast<IrExprMapLit>(a), &y = cast<IrExprMapLit>(b);
            if (x.entries.size() != y.entries.size() || !irEquals(x.type, y.type)) return false;
            for (size_t i = 0; i < x.entries.size(); i++) {
                if (!irExprEquals(x.entries[i].first, y.entries[i].first) || !irExprEquals(x.entries[i].second, y.entries[i].second)) return false;
            }
            return true;
        }
        case IrExprKind::SetLit: {
            const IrExprSetLit &x = cast<IrExprSetLit>(a), &y = cast<IrExprSetLit>(b);
            return exprsEqual(x.elements, y.elements) && irEquals(x.type, y.type);
        }
        case IrExprKind::Index: {
            const IrExprIndex &x = cast<IrExprIndex>(a), &y = cast<IrExprIndex>(b);
            return irExprEquals(x.target, y.target) && irExprEquals(x.index, y.index) && irEquals(x.type, y.type);
        }
        case IrExprKind::Member: {
            const IrExprMember &x = cast<IrExprMember>(a), &y = cast<IrExprMember>(b);
            return irExprEquals(x.target, y.target) && x.name == y.name && irEquals(x.type, y.type);
        }
        case IrExprKind::MethodCall: {
            const IrExprMethodCall &x = cast<IrExprMethodCall>(a), &y = cast<IrExprMethodCall>(b);
            return irExprEquals(x.target, y.target) && x.name == y.name && exprsEqual(x.args, y.args) && irEquals(x.type, y.type);
        }
        case IrExprKind::StructCtor: {
            const IrExprStructCtor &x = cast<IrExprStructCtor>(a), &y = cast<IrExprStructCtor>(b);
            return x.name == y.name && x.fieldNames == y.fieldNames && exprsEqual(x.args, y.args) && irEquals(x.type, y.type);
        }
        case IrExprKind::StringTemplate: {
            const IrExprStringTemplate &x = cast<IrExprStringTemplate>(a), &y = cast<IrExprStringTemplate>(b);
            if (x.parts.size() != y.parts.size()) return false;
            for (size_t i = 0; i < x.parts.size(); i++) {
                const IrTemplatePart &p = x.parts[i], &q = y.parts[i];
                if (p.isLiteral != q.isLiteral) return false;
                if (p.isLiteral ? p.text != q.text : !irExprEquals(p.expr, q.expr)) return false;
            }
            return true;
        }
        case IrExprKind::TupleLit: {
            const IrExprTupleLit &x = cast<IrExprTupleLit>(a), &y = cast<IrExprTupleLit>(b);
            return x.owned == y.owned && exprsEqual(x.elements, y.elements) && irEquals(x.type, y.type);
        }
        case IrExprKind::VariantLit: {
            const IrExprVariantLit &x = cast<IrExprVariantLit>(a), &y = cast<IrExprVariantLit>(b);
            return exprsEqual(x.elements, y.elements) && irEquals(x.type, y.type);
        }
        case IrExprKind::TupleAccess: {
            const IrExprTupleAccess &x = cast<IrExprTupleAccess>(a), &y = cast<IrExprTupleAccess>(b);
            return irExprEquals(x.target, y.target) && x.index == y.index && irEquals(x.type, y.type);
        }
        case IrExprKind::CatchExpr: {
            const IrExprCatchExpr &x = cast<IrExprCatchExpr>(a), &y = cast<IrExprCatchExpr>(b);
            return x.successOnly == y.successOnly && irExprEquals(x.expr, y.expr) && irExprEquals(x.fallback, y.fallback) && irEquals(x.type, y.type);
        }
        case IrExprKind::IfExpr: {
            const IrExprIfExpr &x = cast<IrExprIfExpr>(a), &y = cast<IrExprIfExpr>(b);
            return irExprEquals(x.condition, y.condition) && irExprEquals(x.thenExpr, y.thenExpr) && irExprEquals(x.elseExpr, y.elseExpr) &&
                   irEquals(x.type, y.type);
        }
        case IrExprKind::NumCast: {
            const IrExprNumCast &x = cast<IrExprNumCast>(a), &y = cast<IrExprNumCast>(b);
            return irExprEquals(x.value, y.value) && irEquals(x.type, y.type);
        }
        case IrExprKind::EnumToString: return irExprEquals(cast<IrExprEnumToString>(a).value, cast<IrExprEnumToString>(b).value);
        case IrExprKind::Lambda: {
            const IrExprLambda &x = cast<IrExprLambda>(a), &y = cast<IrExprLambda>(b);
            if (!paramsEqual(x.params, y.params) || !stmtsEqual(x.body, y.body) || !irEquals(x.type, y.type)) return false;
            if (!setsEqual(x.byRefCaptures, y.byRefCaptures) || x.allCapturesByRef != y.allCapturesByRef) return false;
            if (!setsEqual(x.valueCaptures, y.valueCaptures) || !setsEqual(x.cloneCaptures, y.cloneCaptures)) return false;
            if (x.captureInitializers.size() != y.captureInitializers.size()) return false;
            for (const auto& [k, v] : x.captureInitializers) {
                const IrExpr* other = y.captureInitializers.get(k);
                if (!other || !irExprEquals(v, *other)) return false;
            }
            return true;
        }
        case IrExprKind::SlotPattern: {
            const IrExprSlotPattern &x = cast<IrExprSlotPattern>(a), &y = cast<IrExprSlotPattern>(b);
            return x.slotName == y.slotName && x.variantName == y.variantName && x.bindings == y.bindings && typesEqual(x.bindingTypes, y.bindingTypes);
        }
        case IrExprKind::Await: {
            const IrExprAwait &x = cast<IrExprAwait>(a), &y = cast<IrExprAwait>(b);
            return irExprEquals(x.value, y.value) && irEquals(x.type, y.type);
        }
        case IrExprKind::Spread: return irExprEquals(cast<IrExprSpread>(a).array, cast<IrExprSpread>(b).array);
    }
    return false;
}

bool irStmtEquals(const IrStmt& a, const IrStmt& b) {
    if (a.kind() != b.kind()) return false;
    switch (a.kind()) {
        case IrStmtKind::None: return true;
        case IrStmtKind::Exchange: {
            const IrStmtExchange &x = cast<IrStmtExchange>(a), &y = cast<IrStmtExchange>(b);
            return irExprEquals(x.left, y.left) && irExprEquals(x.right, y.right);
        }
        case IrStmtKind::VarDecl: {
            const IrStmtVarDecl &x = cast<IrStmtVarDecl>(a), &y = cast<IrStmtVarDecl>(b);
            return x.name == y.name && irEquals(x.type, y.type) && irExprEquals(x.initializer, y.initializer) &&
                   x.reactiveLifetime == y.reactiveLifetime && x.valueMutable == y.valueMutable && x.lazy == y.lazy && x.ownsValue == y.ownsValue;
        }
        case IrStmtKind::FinDecl: {
            const IrStmtFinDecl &x = cast<IrStmtFinDecl>(a), &y = cast<IrStmtFinDecl>(b);
            return x.name == y.name && irEquals(x.type, y.type) && irExprEquals(x.initializer, y.initializer) &&
                   x.reactiveLifetime == y.reactiveLifetime && x.lazy == y.lazy && x.ownsValue == y.ownsValue;
        }
        case IrStmtKind::LetDecl: {
            const IrStmtLetDecl &x = cast<IrStmtLetDecl>(a), &y = cast<IrStmtLetDecl>(b);
            return x.name == y.name && irEquals(x.type, y.type) && irExprEquals(x.initializer, y.initializer) &&
                   x.reactiveLifetime == y.reactiveLifetime && x.lazy == y.lazy && x.ownsValue == y.ownsValue;
        }
        case IrStmtKind::Assignment: {
            const IrStmtAssignment &x = cast<IrStmtAssignment>(a), &y = cast<IrStmtAssignment>(b);
            return x.name == y.name && irExprEquals(x.value, y.value);
        }
        case IrStmtKind::IndexAssign: {
            const IrStmtIndexAssign &x = cast<IrStmtIndexAssign>(a), &y = cast<IrStmtIndexAssign>(b);
            return irExprEquals(x.target, y.target) && irExprEquals(x.index, y.index) && irExprEquals(x.value, y.value);
        }
        case IrStmtKind::MemberAssign: {
            const IrStmtMemberAssign &x = cast<IrStmtMemberAssign>(a), &y = cast<IrStmtMemberAssign>(b);
            return irExprEquals(x.target, y.target) && x.name == y.name && irExprEquals(x.value, y.value);
        }
        case IrStmtKind::Return: return irExprEquals(cast<IrStmtReturn>(a).value, cast<IrStmtReturn>(b).value);
        case IrStmtKind::ExprStmt: return irExprEquals(cast<IrStmtExprStmt>(a).expr, cast<IrStmtExprStmt>(b).expr);
        case IrStmtKind::If: {
            const IrStmtIf &x = cast<IrStmtIf>(a), &y = cast<IrStmtIf>(b);
            return irExprEquals(x.condition, y.condition) && stmtsEqual(x.thenBranch, y.thenBranch) && optStmtsEqual(x.elseBranch, y.elseBranch);
        }
        case IrStmtKind::Scope: {
            const IrStmtScope &x = cast<IrStmtScope>(a), &y = cast<IrStmtScope>(b);
            return stmtsEqual(x.body, y.body) && x.label == y.label;
        }
        case IrStmtKind::Assert: {
            const IrStmtAssert &x = cast<IrStmtAssert>(a), &y = cast<IrStmtAssert>(b);
            return irExprEquals(x.condition, y.condition) && irExprEquals(x.message, y.message);
        }
        case IrStmtKind::Trace: {
            const IrStmtTrace &x = cast<IrStmtTrace>(a), &y = cast<IrStmtTrace>(b);
            return irExprEquals(x.level, y.level) && irExprEquals(x.message, y.message) && x.variants == y.variants && x.direct == y.direct &&
                   x.toStderr == y.toStderr && x.showLevel == y.showLevel && irExprEquals(x.displayLevel, y.displayLevel);
        }
        case IrStmtKind::While: {
            const IrStmtWhile &x = cast<IrStmtWhile>(a), &y = cast<IrStmtWhile>(b);
            return irExprEquals(x.condition, y.condition) && stmtsEqual(x.body, y.body) && x.label == y.label;
        }
        case IrStmtKind::For: {
            const IrStmtFor &x = cast<IrStmtFor>(a), &y = cast<IrStmtFor>(b);
            return x.counter == y.counter && irExprEquals(x.start, y.start) && irExprEquals(x.end, y.end) && x.inclusive == y.inclusive &&
                   stmtsEqual(x.body, y.body) && irExprEquals(x.step, y.step) && x.descending == y.descending && x.label == y.label &&
                   x.indexName == y.indexName;
        }
        case IrStmtKind::Loop: {
            const IrStmtLoop &x = cast<IrStmtLoop>(a), &y = cast<IrStmtLoop>(b);
            return stmtsEqual(x.body, y.body) && x.label == y.label;
        }
        case IrStmtKind::Break: return cast<IrStmtBreak>(a).label == cast<IrStmtBreak>(b).label;
        case IrStmtKind::Continue: return cast<IrStmtContinue>(a).label == cast<IrStmtContinue>(b).label;
        case IrStmtKind::When: {
            const IrStmtWhen &x = cast<IrStmtWhen>(a), &y = cast<IrStmtWhen>(b);
            if (!irExprEquals(x.scrutinee, y.scrutinee) || x.branches.size() != y.branches.size()) return false;
            for (size_t i = 0; i < x.branches.size(); i++) {
                if (!exprsEqual(x.branches[i].patterns, y.branches[i].patterns) || !stmtsEqual(x.branches[i].body, y.branches[i].body)) return false;
            }
            return optStmtsEqual(x.elseBranch, y.elseBranch);
        }
        case IrStmtKind::Throw: return irExprEquals(cast<IrStmtThrow>(a).value, cast<IrStmtThrow>(b).value);
        case IrStmtKind::Try: {
            const IrStmtTry &x = cast<IrStmtTry>(a), &y = cast<IrStmtTry>(b);
            return stmtsEqual(x.body, y.body) && x.catchName == y.catchName && optStmtsEqual(x.catchBody, y.catchBody);
        }
        case IrStmtKind::Defer: {
            const IrStmtDefer &x = cast<IrStmtDefer>(a), &y = cast<IrStmtDefer>(b);
            return stmtsEqual(x.body, y.body) && x.onFail == y.onFail && x.suppress == y.suppress;
        }
        case IrStmtKind::Effect: {
            const IrStmtEffect &x = cast<IrStmtEffect>(a), &y = cast<IrStmtEffect>(b);
            return x.id == y.id && x.dependencies == y.dependencies && stmtsEqual(x.body, y.body) && x.automatic == y.automatic &&
                   irExprEquals(x.condition, y.condition);
        }
        case IrStmtKind::Yield: return irExprEquals(cast<IrStmtYield>(a).value, cast<IrStmtYield>(b).value);
        case IrStmtKind::ForEach: {
            const IrStmtForEach &x = cast<IrStmtForEach>(a), &y = cast<IrStmtForEach>(b);
            return x.elem == y.elem && irExprEquals(x.iterable, y.iterable) && stmtsEqual(x.body, y.body) && x.indexName == y.indexName &&
                   x.label == y.label && x.ownsIterable == y.ownsIterable;
        }
    }
    return false;
}

// -- Program accessors -----------------------------------------------------------------------

std::vector<IrStmt> IrProgram::globals() const {
    std::vector<IrStmt> out;
    for (const IrTopLevel& item : items) {
        if (const IrTopLevelGlobal* g = as<IrTopLevelGlobal>(item)) out.push_back(g->stmt);
    }
    return out;
}

std::vector<const IrFunction*> IrProgram::functions() const {
    std::vector<const IrFunction*> out;
    for (const IrTopLevel& item : items) {
        if (const IrTopLevelFunc* f = as<IrTopLevelFunc>(item)) out.push_back(&f->function);
    }
    return out;
}

std::vector<const IrTopLevelTest*> IrProgram::tests() const {
    std::vector<const IrTopLevelTest*> out;
    for (const IrTopLevel& item : items) {
        if (const IrTopLevelTest* t = as<IrTopLevelTest>(item)) out.push_back(t);
    }
    return out;
}

// -- prettyPrint -----------------------------------------------------------------------------

namespace {

/** Code points as text. */
std::string codePointText(int32_t cp) {
    std::string out;
    appendCodePoint(out, (uint32_t)cp);
    return out;
}

/** A list of strings as `[a, b]`. */
std::string listText(const std::vector<std::string>& items) { return "[" + join(items, ", ") + "]"; }

std::string optionalText(const std::optional<std::string>& value) { return value ? *value : "null"; }

const IrExpr* qualifiedEnumValue(const IrExprStringTemplate& t) {
    if (t.parts.size() != 2) return nullptr;
    if (!t.parts[0].isLiteral) return nullptr;
    if (t.parts[1].isLiteral) return nullptr;
    const IrExprEnumToString* value = as<IrExprEnumToString>(t.parts[1].expr);
    if (!value) return nullptr;
    const IrTypeNamed* named = irAs<IrTypeNamed>(typeOf(value->value));
    if (!named) return nullptr;
    return t.parts[0].text == named->name + "." ? &value->value : nullptr;
}

std::string prettyContent(const IrExprStringTemplate& t) {
    std::string out;
    for (const IrTemplatePart& part : t.parts) {
        if (part.isLiteral) {
            out += replaceAll(replaceAll(replaceAll(part.text, "\\", "\\\\"), "\"", "\\\""), "\n", "\\n");
        } else {
            const IrExprStringTemplate* nested = as<IrExprStringTemplate>(part.expr);
            const IrExpr* enumValue = nested ? qualifiedEnumValue(*nested) : nullptr;
            if (enumValue) {
                out += "${" + prettyPrint(*enumValue) + "}";
            } else if (nested) {
                out += prettyContent(*nested);
            } else {
                out += "${" + prettyPrint(part.expr) + "}";
            }
        }
    }
    return out;
}

std::string joinPretty(const std::vector<IrExpr>& items) {
    std::vector<std::string> parts;
    parts.reserve(items.size());
    for (const IrExpr& e : items) parts.push_back(prettyPrint(e));
    return join(parts, ", ");
}

const char* binarySymbol(IrBinaryOp op) {
    switch (op) {
        case IrBinaryOp::ADD: return "+";
        case IrBinaryOp::SUB: return "-";
        case IrBinaryOp::MUL: return "*";
        case IrBinaryOp::DIV: return "/";
        case IrBinaryOp::MOD: return "%";
        case IrBinaryOp::EQ: return "==";
        case IrBinaryOp::NEQ: return "!=";
        case IrBinaryOp::LT: return "<";
        case IrBinaryOp::LTE: return "<=";
        case IrBinaryOp::GT: return ">";
        case IrBinaryOp::GTE: return ">=";
        case IrBinaryOp::AND: return "&&";
        case IrBinaryOp::BIT_AND: return "&";
        case IrBinaryOp::BIT_OR: return "|";
        case IrBinaryOp::BIT_XOR: return "^";
        case IrBinaryOp::SHL: return "<<";
        case IrBinaryOp::SHR: return ">>";
        case IrBinaryOp::USHR: return ">>>";
        case IrBinaryOp::OR: return "||";
    }
    return "";
}

void appendLine(std::string& sb, const std::string& line) {
    sb += line;
    sb += '\n';
}

/** `outer: ` in front of a loop `break:outer` and `continue:outer` can name. */
std::string labelled(const std::optional<std::string>& label) { return label ? *label + ": " : ""; }

std::string repeatPad(int indent) {
    std::string pad;
    for (int i = 0; i < indent; i++) pad += "    ";
    return pad;
}

std::string bindingKeyword(bool lazy, const std::optional<ReactiveLifetime>& lifetime, const char* keyword) {
    std::vector<std::string> words;
    if (lazy) words.push_back("lazy");
    if (lifetime) words.push_back(spelling(*lifetime));
    words.push_back(keyword);
    return join(words, " ");
}

}  // namespace

std::string prettyPrint(const IrExpr& expr) {
    switch (expr.kind()) {
        case IrExprKind::None: return "null";
        case IrExprKind::UnitLiteral: return "Unit";
        case IrExprKind::IntLiteral: return str((long long)cast<IrExprIntLiteral>(expr).value);
        case IrExprKind::DoubleLiteral: return doubleText(cast<IrExprDoubleLiteral>(expr).value);
        case IrExprKind::StringLiteral: return "\"" + cast<IrExprStringLiteral>(expr).value + "\"";
        case IrExprKind::EnumLiteral: {
            const IrExprEnumLiteral& e = cast<IrExprEnumLiteral>(expr);
            return e.enumName + "." + e.variant;
        }
        case IrExprKind::BoolLiteral: return cast<IrExprBoolLiteral>(expr).value ? "true" : "false";
        case IrExprKind::CharLiteral: return "'" + codePointText(cast<IrExprCharLiteral>(expr).value) + "'";
        case IrExprKind::Var: return cast<IrExprVar>(expr).name;
        case IrExprKind::Unary: {
            const IrExprUnary& e = cast<IrExprUnary>(expr);
            const char* op = e.op == IrUnaryOp::NEG ? "-" : e.op == IrUnaryOp::NOT ? "!" : "~";
            return std::string("(") + op + prettyPrint(e.operand) + ")";
        }
        case IrExprKind::IncDec: {
            const IrExprIncDec& e = cast<IrExprIncDec>(expr);
            return std::string(e.prefix ? "prefix" : "postfix") + (e.delta > 0 ? "++" : "--") + e.target->name;
        }
        case IrExprKind::Binary: {
            const IrExprBinary& e = cast<IrExprBinary>(expr);
            return "(" + prettyPrint(e.left) + " " + binarySymbol(e.op) + " " + prettyPrint(e.right) + ")";
        }
        case IrExprKind::Call: {
            // An indirect call has no name: the value being called is the receiver.
            const IrExprCall& e = cast<IrExprCall>(expr);
            return (e.receiver ? prettyPrint(e.receiver) : e.name) + "(" + joinPretty(e.args) + ")";
        }
        case IrExprKind::ArrayLiteral: return "[" + joinPretty(cast<IrExprArrayLiteral>(expr).elements) + "]";
        case IrExprKind::MapLit: {
            std::vector<std::string> parts;
            for (const auto& [k, v] : cast<IrExprMapLit>(expr).entries) parts.push_back(prettyPrint(k) + " : " + prettyPrint(v));
            return "[" + join(parts, ", ") + "]";
        }
        case IrExprKind::SetLit: return "![" + joinPretty(cast<IrExprSetLit>(expr).elements) + "]";
        case IrExprKind::Index: {
            const IrExprIndex& e = cast<IrExprIndex>(expr);
            return prettyPrint(e.target) + "[" + prettyPrint(e.index) + "]";
        }
        case IrExprKind::Member: {
            const IrExprMember& e = cast<IrExprMember>(expr);
            return prettyPrint(e.target) + "." + e.name;
        }
        case IrExprKind::MethodCall: {
            const IrExprMethodCall& e = cast<IrExprMethodCall>(expr);
            return prettyPrint(e.target) + "." + e.name + "(" + joinPretty(e.args) + ")";
        }
        case IrExprKind::StructCtor: {
            const IrExprStructCtor& e = cast<IrExprStructCtor>(expr);
            return e.name + "(" + joinPretty(e.args) + ")";
        }
        case IrExprKind::StringTemplate: return "\"" + prettyContent(cast<IrExprStringTemplate>(expr)) + "\"";
        case IrExprKind::TupleLit: return "(" + joinPretty(cast<IrExprTupleLit>(expr).elements) + ")";
        case IrExprKind::VariantLit: return "var(" + joinPretty(cast<IrExprVariantLit>(expr).elements) + ")";
        case IrExprKind::TupleAccess: {
            const IrExprTupleAccess& e = cast<IrExprTupleAccess>(expr);
            return prettyPrint(e.target) + "." + str(e.index);
        }
        case IrExprKind::CatchExpr: {
            const IrExprCatchExpr& e = cast<IrExprCatchExpr>(expr);
            return "(" + prettyPrint(e.expr) + " catch " + prettyPrint(e.fallback) + ")";
        }
        case IrExprKind::IfExpr: {
            const IrExprIfExpr& e = cast<IrExprIfExpr>(expr);
            return "(if " + prettyPrint(e.condition) + " { " + prettyPrint(e.thenExpr) + " } else { " + prettyPrint(e.elseExpr) + " })";
        }
        case IrExprKind::NumCast: {
            const IrExprNumCast& e = cast<IrExprNumCast>(expr);
            return "(" + prettyPrint(e.value) + " as " + toString(e.type) + ")";
        }
        case IrExprKind::EnumToString: return prettyPrint(cast<IrExprEnumToString>(expr).value);
        case IrExprKind::Lambda: {
            std::vector<std::string> parts;
            for (const auto& [n, t] : cast<IrExprLambda>(expr).params) parts.push_back(n + ": " + toString(t));
            return "{ " + join(parts, ", ") + " -> ... }";
        }
        case IrExprKind::SlotPattern: {
            const IrExprSlotPattern& e = cast<IrExprSlotPattern>(expr);
            return e.slotName + "." + e.variantName + "(" + join(e.bindings, ",") + ")";
        }
        case IrExprKind::Await: return "await " + prettyPrint(cast<IrExprAwait>(expr).value);
        case IrExprKind::Spread: return "..." + prettyPrint(cast<IrExprSpread>(expr).array);
    }
    return "";
}

void prettyPrint(std::string& sb, const IrStmt& stmt, int indent) {
    std::string pad = repeatPad(indent);
    auto binding = [&](const std::string& keyword, const std::string& name, const IrType& type, const IrExpr& initializer) {
        appendLine(sb, pad + keyword + " " + name + ": " + toString(type) + " = " + prettyPrint(initializer));
    };
    auto block = [&](const std::vector<IrStmt>& body, int depth) {
        for (const IrStmt& s : body) prettyPrint(sb, s, depth);
    };
    switch (stmt.kind()) {
        case IrStmtKind::None:
            break;
        case IrStmtKind::VarDecl: {
            const IrStmtVarDecl& s = cast<IrStmtVarDecl>(stmt);
            binding(bindingKeyword(s.lazy, s.reactiveLifetime, s.valueMutable ? "var" : "val"), s.name, s.type, s.initializer);
            break;
        }
        case IrStmtKind::FinDecl: {
            const IrStmtFinDecl& s = cast<IrStmtFinDecl>(stmt);
            binding(bindingKeyword(s.lazy, s.reactiveLifetime, "fin"), s.name, s.type, s.initializer);
            break;
        }
        case IrStmtKind::LetDecl: {
            const IrStmtLetDecl& s = cast<IrStmtLetDecl>(stmt);
            binding(bindingKeyword(s.lazy, s.reactiveLifetime, "let"), s.name, s.type, s.initializer);
            break;
        }
        case IrStmtKind::Assignment: {
            const IrStmtAssignment& s = cast<IrStmtAssignment>(stmt);
            appendLine(sb, pad + s.name + " = " + prettyPrint(s.value));
            break;
        }
        case IrStmtKind::Exchange: {
            const IrStmtExchange& s = cast<IrStmtExchange>(stmt);
            appendLine(sb, pad + prettyPrint(s.left) + " <> " + prettyPrint(s.right));
            break;
        }
        case IrStmtKind::IndexAssign: {
            const IrStmtIndexAssign& s = cast<IrStmtIndexAssign>(stmt);
            appendLine(sb, pad + prettyPrint(s.target) + "[" + prettyPrint(s.index) + "] = " + prettyPrint(s.value));
            break;
        }
        case IrStmtKind::MemberAssign: {
            const IrStmtMemberAssign& s = cast<IrStmtMemberAssign>(stmt);
            appendLine(sb, pad + prettyPrint(s.target) + "." + s.name + " = " + prettyPrint(s.value));
            break;
        }
        case IrStmtKind::Return: {
            const IrStmtReturn& s = cast<IrStmtReturn>(stmt);
            appendLine(sb, s.value ? pad + "return " + prettyPrint(s.value) : pad + "return");
            break;
        }
        case IrStmtKind::ExprStmt: appendLine(sb, pad + prettyPrint(cast<IrStmtExprStmt>(stmt).expr)); break;
        case IrStmtKind::If: {
            const IrStmtIf& s = cast<IrStmtIf>(stmt);
            appendLine(sb, pad + "if " + prettyPrint(s.condition) + " {");
            block(s.thenBranch, indent + 1);
            if (s.elseBranch) {
                appendLine(sb, pad + "} else {");
                block(*s.elseBranch, indent + 1);
            }
            appendLine(sb, pad + "}");
            break;
        }
        case IrStmtKind::Scope: {
            const IrStmtScope& s = cast<IrStmtScope>(stmt);
            std::string named = s.label ? " \"" + *s.label + "\"" : "";
            appendLine(sb, pad + "scope" + named + " {");
            block(s.body, indent + 1);
            appendLine(sb, pad + "}");
            break;
        }
        case IrStmtKind::Assert: {
            const IrStmtAssert& s = cast<IrStmtAssert>(stmt);
            appendLine(sb, pad + "assert " + prettyPrint(s.condition) + " { " + prettyPrint(s.message) + " }");
            break;
        }
        case IrStmtKind::Trace: {
            const IrStmtTrace& s = cast<IrStmtTrace>(stmt);
            const IrExprCall* call = as<IrExprCall>(s.message);
            if (s.direct) {
                std::string selected = s.showLevel ? prettyPrint(s.displayLevel) + " " : "";
                appendLine(sb, pad + "trace " + selected + prettyPrint(s.message));
            } else if (call && startsWith(call->name, "__") && contains(call->name, "_lambda")) {
                appendLine(sb, pad + "trace " + prettyPrint(s.displayLevel) + " " + prettyPrint(s.message));
            } else {
                appendLine(sb, pad + "trace " + prettyPrint(s.level) + " { " + prettyPrint(s.message) + " }");
            }
            break;
        }
        case IrStmtKind::While: {
            const IrStmtWhile& s = cast<IrStmtWhile>(stmt);
            appendLine(sb, pad + labelled(s.label) + "while " + prettyPrint(s.condition) + " {");
            block(s.body, indent + 1);
            appendLine(sb, pad + "}");
            break;
        }
        case IrStmtKind::For: {
            const IrStmtFor& s = cast<IrStmtFor>(stmt);
            std::string op = s.descending ? ">.." : s.inclusive ? ".." : "..<";
            std::string stepPart = s.step ? " by " + prettyPrint(s.step) : "";
            std::string indexPart = s.indexName ? " with " + *s.indexName : "";
            appendLine(sb, pad + labelled(s.label) + "for " + s.counter + " in " + prettyPrint(s.start) + op + prettyPrint(s.end) + stepPart +
                               indexPart + " {");
            block(s.body, indent + 1);
            appendLine(sb, pad + "}");
            break;
        }
        case IrStmtKind::Loop: {
            const IrStmtLoop& s = cast<IrStmtLoop>(stmt);
            appendLine(sb, pad + labelled(s.label) + "loop {");
            block(s.body, indent + 1);
            appendLine(sb, pad + "}");
            break;
        }
        case IrStmtKind::Break: {
            const IrStmtBreak& s = cast<IrStmtBreak>(stmt);
            appendLine(sb, pad + "break" + (s.label ? " @" + *s.label : ""));
            break;
        }
        case IrStmtKind::Continue: {
            const IrStmtContinue& s = cast<IrStmtContinue>(stmt);
            appendLine(sb, pad + "continue" + (s.label ? " @" + *s.label : ""));
            break;
        }
        case IrStmtKind::When: {
            const IrStmtWhen& s = cast<IrStmtWhen>(stmt);
            appendLine(sb, pad + "when " + prettyPrint(s.scrutinee) + " {");
            for (const IrWhenBranch& b : s.branches) {
                appendLine(sb, pad + "    " + joinPretty(b.patterns) + " {");
                block(b.body, indent + 2);
                appendLine(sb, pad + "    }");
            }
            if (s.elseBranch) {
                appendLine(sb, pad + "    else {");
                block(*s.elseBranch, indent + 2);
                appendLine(sb, pad + "    }");
            }
            appendLine(sb, pad + "}");
            break;
        }
        case IrStmtKind::Throw: appendLine(sb, pad + "throw " + prettyPrint(cast<IrStmtThrow>(stmt).value)); break;
        case IrStmtKind::Defer: {
            appendLine(sb, pad + "defer {");
            block(cast<IrStmtDefer>(stmt).body, indent + 1);
            appendLine(sb, pad + "}");
            break;
        }
        case IrStmtKind::Effect: {
            const IrStmtEffect& s = cast<IrStmtEffect>(stmt);
            std::string deps = s.automatic ? "" : " [" + join(s.dependencies, ", ") + "]";
            appendLine(sb, pad + "effect" + deps + " {");
            block(s.body, indent + 1);
            appendLine(sb, pad + "}");
            break;
        }
        case IrStmtKind::Yield: appendLine(sb, pad + "yield " + prettyPrint(cast<IrStmtYield>(stmt).value)); break;
        case IrStmtKind::ForEach: {
            const IrStmtForEach& s = cast<IrStmtForEach>(stmt);
            std::string indexPart = s.indexName ? " with " + *s.indexName : "";
            appendLine(sb, pad + labelled(s.label) + "for " + s.elem + " in " + prettyPrint(s.iterable) + indexPart + " {");
            block(s.body, indent + 1);
            appendLine(sb, pad + "}");
            break;
        }
        case IrStmtKind::Try: {
            const IrStmtTry& s = cast<IrStmtTry>(stmt);
            appendLine(sb, pad + "try {");
            block(s.body, indent + 1);
            if (s.catchBody) {
                std::string bind = s.catchName ? *s.catchName + " -> " : "";
                appendLine(sb, pad + "} catch { " + bind);
                block(*s.catchBody, indent + 1);
            }
            appendLine(sb, pad + "}");
            break;
        }
    }
}

void prettyPrint(std::string& sb, const IrFunction& function, int indent) {
    std::string pad = repeatPad(indent);
    std::vector<std::string> params;
    for (const auto& [name, type] : function.params) params.push_back(name + ": " + toString(type));
    std::string keyword;
    if (function.isReactive) keyword += "react ";
    if (function.isTask) keyword += "async ";
    keyword += "func";
    std::string unsafe = function.isUnsafe ? "unsafe " : "";
    appendLine(sb, pad + unsafe + keyword + " " + function.name + "(" + join(params, ", ") + "): " + toString(function.returnType) + " {");
    for (const IrStmt& stmt : function.body) prettyPrint(sb, stmt, indent + 1);
    appendLine(sb, pad + "}");
}

namespace {

/** What an item is called, which is how sourceNames identifies one. */
std::optional<std::string> nameOf(const IrTopLevel& item) {
    switch (item.kind()) {
        case IrTopLevelKind::Func: return cast<IrTopLevelFunc>(item).function.name;
        case IrTopLevelKind::Enum: return cast<IrTopLevelEnum>(item).name;
        case IrTopLevelKind::Test: return cast<IrTopLevelTest>(item).name;
        case IrTopLevelKind::Struct: return cast<IrTopLevelStruct>(item).name;
        case IrTopLevelKind::Global: {
            const IrStmt& stmt = cast<IrTopLevelGlobal>(item).stmt;
            if (const IrStmtVarDecl* v = as<IrStmtVarDecl>(stmt)) return v->name;
            if (const IrStmtFinDecl* f = as<IrStmtFinDecl>(stmt)) return f->name;
            if (const IrStmtLetDecl* l = as<IrStmtLetDecl>(stmt)) return l->name;
            return std::nullopt;
        }
        // A backend declaration is the toolchain's, never the file's.
        case IrTopLevelKind::Extern:
        case IrTopLevelKind::None:
            return std::nullopt;
    }
    return std::nullopt;
}

}  // namespace

std::string IrProgram::prettyPrint() const { return prettyPrint(OrderedSet<std::string>{}); }

std::string IrProgram::prettyPrint(const OrderedSet<std::string>& only) const {
    std::string sb;
    if (moduleName) {
        appendLine(sb, "module " + *moduleName);
        sb += '\n';
    }
    std::vector<IrTopLevel> shown;
    for (const IrTopLevel& item : items) {
        if (only.empty()) {
            shown.push_back(item);
        } else if (std::optional<std::string> n = nameOf(item); n && only.contains(*n)) {
            shown.push_back(item);
        }
    }
    for (size_t i = 0; i < shown.size(); i++) {
        const IrTopLevel& item = shown[i];
        bool notLast = i + 1 < shown.size();
        switch (item.kind()) {
            case IrTopLevelKind::None:
                break;
            case IrTopLevelKind::Global:
                azora::prettyPrint(sb, cast<IrTopLevelGlobal>(item).stmt, 0);
                // Blank line after a global if the next item is a function.
                if (notLast && is<IrTopLevelFunc>(shown[i + 1])) sb += '\n';
                break;
            case IrTopLevelKind::Func:
                azora::prettyPrint(sb, cast<IrTopLevelFunc>(item).function, 0);
                if (notLast) sb += '\n';
                break;
            case IrTopLevelKind::Enum: {
                const IrTopLevelEnum& e = cast<IrTopLevelEnum>(item);
                appendLine(sb, "enum " + e.name + " {");
                for (const std::string& v : e.variants) appendLine(sb, "    " + v);
                appendLine(sb, "}");
                if (notLast) sb += '\n';
                break;
            }
            case IrTopLevelKind::Test: {
                const IrTopLevelTest& t = cast<IrTopLevelTest>(item);
                appendLine(sb, std::string("test TestMethod.") + (t.method == TestMethod::All ? "All" : "This") + " \"" + t.name + "\" {");
                for (const IrStmt& stmt : t.body) azora::prettyPrint(sb, stmt, 1);
                appendLine(sb, "}");
                if (notLast) sb += '\n';
                break;
            }
            case IrTopLevelKind::Struct: {
                const IrTopLevelStruct& s = cast<IrTopLevelStruct>(item);
                if (s.fields.empty()) {
                    appendLine(sb, "pack " + s.name + " {}");
                } else {
                    appendLine(sb, "pack " + s.name + " {");
                    for (const IrField& f : s.fields) appendLine(sb, "    " + f.name + ": " + toString(f.type));
                    appendLine(sb, "}");
                }
                if (notLast) sb += '\n';
                break;
            }
            case IrTopLevelKind::Extern: {
                const IrTopLevelExtern& e = cast<IrTopLevelExtern>(item);
                std::vector<std::string> params;
                for (const auto& [n, t] : e.params) params.push_back(n + ": " + toString(t));
                appendLine(sb, "bridge func " + e.name + "(" + join(params, ", ") + "): " + toString(e.returnType));
                if (notLast) sb += '\n';
                break;
            }
        }
    }
    return trimEnd(sb);
}

// -- dumpTree --------------------------------------------------------------------------------

namespace {

void dumpIrExprTree(std::string& sb, const IrExpr& expr, const std::string& indent);

void dumpIrStmtTree(std::string& sb, const IrStmt& stmt, const std::string& indent) {
    const std::string in4 = indent + "    ";
    const std::string in8 = indent + "        ";
    auto stmts = [&](const std::vector<IrStmt>& body, const std::string& at) {
        for (const IrStmt& s : body) dumpIrStmtTree(sb, s, at);
    };
    switch (stmt.kind()) {
        case IrStmtKind::None:
            break;
        case IrStmtKind::VarDecl: {
            const IrStmtVarDecl& s = cast<IrStmtVarDecl>(stmt);
            appendLine(sb, indent + "IrVarDecl(name=" + s.name + ", type=" + toString(s.type) + ")");
            appendLine(sb, in4 + "init:");
            dumpIrExprTree(sb, s.initializer, in8);
            break;
        }
        case IrStmtKind::FinDecl: {
            const IrStmtFinDecl& s = cast<IrStmtFinDecl>(stmt);
            appendLine(sb, indent + "IrFinDecl(name=" + s.name + ", type=" + toString(s.type) + ")");
            appendLine(sb, in4 + "init:");
            dumpIrExprTree(sb, s.initializer, in8);
            break;
        }
        case IrStmtKind::LetDecl: {
            const IrStmtLetDecl& s = cast<IrStmtLetDecl>(stmt);
            appendLine(sb, indent + "IrLetDecl(name=" + s.name + ", type=" + toString(s.type) + ")");
            appendLine(sb, in4 + "init:");
            dumpIrExprTree(sb, s.initializer, in8);
            break;
        }
        case IrStmtKind::Assignment: {
            const IrStmtAssignment& s = cast<IrStmtAssignment>(stmt);
            appendLine(sb, indent + "IrAssignment(name=" + s.name + ")");
            appendLine(sb, in4 + "value:");
            dumpIrExprTree(sb, s.value, in8);
            break;
        }
        case IrStmtKind::Exchange: {
            const IrStmtExchange& s = cast<IrStmtExchange>(stmt);
            appendLine(sb, indent + "IrExchange");
            dumpIrExprTree(sb, s.left, in4);
            dumpIrExprTree(sb, s.right, in4);
            break;
        }
        case IrStmtKind::IndexAssign: {
            const IrStmtIndexAssign& s = cast<IrStmtIndexAssign>(stmt);
            appendLine(sb, indent + "IrIndexAssign");
            appendLine(sb, in4 + "target:");
            dumpIrExprTree(sb, s.target, in8);
            appendLine(sb, in4 + "index:");
            dumpIrExprTree(sb, s.index, in8);
            appendLine(sb, in4 + "value:");
            dumpIrExprTree(sb, s.value, in8);
            break;
        }
        case IrStmtKind::MemberAssign: {
            const IrStmtMemberAssign& s = cast<IrStmtMemberAssign>(stmt);
            appendLine(sb, indent + "IrMemberAssign(name=" + s.name + ")");
            appendLine(sb, in4 + "target:");
            dumpIrExprTree(sb, s.target, in8);
            appendLine(sb, in4 + "value:");
            dumpIrExprTree(sb, s.value, in8);
            break;
        }
        case IrStmtKind::Return: {
            const IrStmtReturn& s = cast<IrStmtReturn>(stmt);
            appendLine(sb, indent + "IrReturn");
            if (s.value) dumpIrExprTree(sb, s.value, in4);
            break;
        }
        case IrStmtKind::ExprStmt:
            appendLine(sb, indent + "IrExprStmt");
            dumpIrExprTree(sb, cast<IrStmtExprStmt>(stmt).expr, in4);
            break;
        case IrStmtKind::Scope:
            appendLine(sb, indent + "IrScope");
            stmts(cast<IrStmtScope>(stmt).body, in4);
            break;
        case IrStmtKind::If: {
            const IrStmtIf& s = cast<IrStmtIf>(stmt);
            appendLine(sb, indent + "IrIf");
            appendLine(sb, in4 + "condition:");
            dumpIrExprTree(sb, s.condition, in8);
            appendLine(sb, in4 + "then:");
            stmts(s.thenBranch, in8);
            if (s.elseBranch) {
                appendLine(sb, in4 + "else:");
                stmts(*s.elseBranch, in8);
            }
            break;
        }
        case IrStmtKind::Assert: {
            const IrStmtAssert& s = cast<IrStmtAssert>(stmt);
            appendLine(sb, indent + "IrAssert");
            appendLine(sb, in4 + "condition:");
            dumpIrExprTree(sb, s.condition, in8);
            appendLine(sb, in4 + "message:");
            dumpIrExprTree(sb, s.message, in8);
            break;
        }
        case IrStmtKind::Trace: {
            const IrStmtTrace& s = cast<IrStmtTrace>(stmt);
            appendLine(sb, indent + "IrTrace");
            appendLine(sb, in4 + "level:");
            dumpIrExprTree(sb, s.level, in8);
            appendLine(sb, in4 + "message:");
            dumpIrExprTree(sb, s.message, in8);
            break;
        }
        case IrStmtKind::While: {
            const IrStmtWhile& s = cast<IrStmtWhile>(stmt);
            appendLine(sb, indent + "IrWhile");
            appendLine(sb, in4 + "condition:");
            dumpIrExprTree(sb, s.condition, in8);
            appendLine(sb, in4 + "body:");
            stmts(s.body, in8);
            break;
        }
        case IrStmtKind::For: {
            const IrStmtFor& s = cast<IrStmtFor>(stmt);
            appendLine(sb, indent + "IrFor(counter=" + s.counter + ", inclusive=" + str(s.inclusive) + ", descending=" + str(s.descending) +
                               ", index=" + optionalText(s.indexName) + ")");
            appendLine(sb, in4 + "start:");
            dumpIrExprTree(sb, s.start, in8);
            appendLine(sb, in4 + "end:");
            dumpIrExprTree(sb, s.end, in8);
            if (s.step) {
                appendLine(sb, in4 + "step:");
                dumpIrExprTree(sb, s.step, in8);
            }
            appendLine(sb, in4 + "body:");
            stmts(s.body, in8);
            break;
        }
        case IrStmtKind::Loop:
            appendLine(sb, indent + "IrLoop");
            appendLine(sb, in4 + "body:");
            stmts(cast<IrStmtLoop>(stmt).body, in8);
            break;
        case IrStmtKind::Break: appendLine(sb, indent + "IrBreak(label=" + optionalText(cast<IrStmtBreak>(stmt).label) + ")"); break;
        case IrStmtKind::Continue: appendLine(sb, indent + "IrContinue(label=" + optionalText(cast<IrStmtContinue>(stmt).label) + ")"); break;
        case IrStmtKind::When: {
            const IrStmtWhen& s = cast<IrStmtWhen>(stmt);
            appendLine(sb, indent + "IrWhen");
            appendLine(sb, in4 + "scrutinee:");
            dumpIrExprTree(sb, s.scrutinee, in8);
            for (const IrWhenBranch& b : s.branches) {
                appendLine(sb, in4 + "branch:");
                for (const IrExpr& p : b.patterns) dumpIrExprTree(sb, p, in8);
                stmts(b.body, in8);
            }
            if (s.elseBranch) {
                appendLine(sb, in4 + "else:");
                stmts(*s.elseBranch, in8);
            }
            break;
        }
        case IrStmtKind::Throw:
            appendLine(sb, indent + "IrThrow");
            dumpIrExprTree(sb, cast<IrStmtThrow>(stmt).value, in4);
            break;
        case IrStmtKind::Try: {
            const IrStmtTry& s = cast<IrStmtTry>(stmt);
            appendLine(sb, indent + "IrTry(catchName=" + optionalText(s.catchName) + ")");
            appendLine(sb, in4 + "body:");
            stmts(s.body, in8);
            if (s.catchBody) {
                appendLine(sb, in4 + "catch:");
                stmts(*s.catchBody, in8);
            }
            break;
        }
        case IrStmtKind::Defer:
            appendLine(sb, indent + "IrDefer");
            stmts(cast<IrStmtDefer>(stmt).body, in4);
            break;
        case IrStmtKind::Effect: {
            const IrStmtEffect& s = cast<IrStmtEffect>(stmt);
            appendLine(sb, indent + "IrEffect(id=" + str(s.id) + ", deps=" + listText(s.dependencies) + ", automatic=" + str(s.automatic) + ")");
            stmts(s.body, in4);
            break;
        }
        case IrStmtKind::Yield:
            appendLine(sb, indent + "IrYield");
            dumpIrExprTree(sb, cast<IrStmtYield>(stmt).value, in4);
            break;
        case IrStmtKind::ForEach: {
            const IrStmtForEach& s = cast<IrStmtForEach>(stmt);
            appendLine(sb, indent + "IrForEach(elem=" + s.elem + ", index=" + optionalText(s.indexName) + ")");
            appendLine(sb, in4 + "iterable:");
            dumpIrExprTree(sb, s.iterable, in8);
            appendLine(sb, in4 + "body:");
            stmts(s.body, in8);
            break;
        }
    }
}

void dumpIrExprTree(std::string& sb, const IrExpr& expr, const std::string& indent) {
    const std::string in4 = indent + "    ";
    const std::string in8 = indent + "        ";
    auto exprs = [&](const std::vector<IrExpr>& items) {
        for (const IrExpr& e : items) dumpIrExprTree(sb, e, in4);
    };
    std::string type = expr ? toString(typeOf(expr)) : "";
    switch (expr.kind()) {
        case IrExprKind::None:
            break;
        case IrExprKind::UnitLiteral: appendLine(sb, indent + "IrUnitLiteral : Unit"); break;
        case IrExprKind::IntLiteral:
            appendLine(sb, indent + "IrIntLiteral(" + str((long long)cast<IrExprIntLiteral>(expr).value) + ") : " + type);
            break;
        case IrExprKind::DoubleLiteral:
            appendLine(sb, indent + "IrDoubleLiteral(" + doubleText(cast<IrExprDoubleLiteral>(expr).value) + ") : " + type);
            break;
        case IrExprKind::StringLiteral: appendLine(sb, indent + "IrStringLiteral(\"" + cast<IrExprStringLiteral>(expr).value + "\") : String"); break;
        case IrExprKind::EnumLiteral: {
            const IrExprEnumLiteral& e = cast<IrExprEnumLiteral>(expr);
            appendLine(sb, indent + "IrEnumLiteral(" + e.enumName + "." + e.variant + ") : " + e.enumName);
            break;
        }
        case IrExprKind::BoolLiteral: appendLine(sb, indent + "IrBoolLiteral(" + str(cast<IrExprBoolLiteral>(expr).value) + ") : Bool"); break;
        case IrExprKind::CharLiteral: appendLine(sb, indent + "IrCharLiteral('" + codePointText(cast<IrExprCharLiteral>(expr).value) + "') : Char"); break;
        case IrExprKind::Var: appendLine(sb, indent + "IrVar(" + cast<IrExprVar>(expr).name + ") : " + type); break;
        case IrExprKind::NumCast:
            appendLine(sb, indent + "IrNumCast : " + type);
            dumpIrExprTree(sb, cast<IrExprNumCast>(expr).value, in4);
            break;
        case IrExprKind::EnumToString:
            appendLine(sb, indent + "IrEnumToString : String");
            dumpIrExprTree(sb, cast<IrExprEnumToString>(expr).value, in4);
            break;
        case IrExprKind::Binary: {
            const IrExprBinary& e = cast<IrExprBinary>(expr);
            appendLine(sb, indent + "IrBinary(op=" + name(e.op) + ") : " + type);
            dumpIrExprTree(sb, e.left, in4);
            dumpIrExprTree(sb, e.right, in4);
            break;
        }
        case IrExprKind::Unary: {
            const IrExprUnary& e = cast<IrExprUnary>(expr);
            appendLine(sb, indent + "IrUnary(op=" + name(e.op) + ") : " + type);
            dumpIrExprTree(sb, e.operand, in4);
            break;
        }
        case IrExprKind::IncDec: {
            const IrExprIncDec& e = cast<IrExprIncDec>(expr);
            appendLine(sb, indent + "IrIncDec(" + (e.prefix ? "prefix" : "postfix") + ", delta=" + str(e.delta) + ", target=" + e.target->name + ") : " + type);
            break;
        }
        case IrExprKind::Call: {
            const IrExprCall& e = cast<IrExprCall>(expr);
            appendLine(sb, indent + "IrCall(name=" + e.name + ") : " + type);
            exprs(e.args);
            break;
        }
        case IrExprKind::ArrayLiteral:
            appendLine(sb, indent + "IrArrayLiteral : " + type);
            exprs(cast<IrExprArrayLiteral>(expr).elements);
            break;
        case IrExprKind::MapLit:
            appendLine(sb, indent + "IrMapLiteral : " + type);
            for (const auto& [k, v] : cast<IrExprMapLit>(expr).entries) {
                appendLine(sb, in4 + "entry:");
                dumpIrExprTree(sb, k, in8);
                dumpIrExprTree(sb, v, in8);
            }
            break;
        case IrExprKind::SetLit:
            appendLine(sb, indent + "IrSetLiteral : " + type);
            exprs(cast<IrExprSetLit>(expr).elements);
            break;
        case IrExprKind::Index: {
            const IrExprIndex& e = cast<IrExprIndex>(expr);
            appendLine(sb, indent + "IrIndex : " + type);
            appendLine(sb, in4 + "target:");
            dumpIrExprTree(sb, e.target, in8);
            appendLine(sb, in4 + "index:");
            dumpIrExprTree(sb, e.index, in8);
            break;
        }
        case IrExprKind::Member: {
            const IrExprMember& e = cast<IrExprMember>(expr);
            appendLine(sb, indent + "IrMember(name=" + e.name + ") : " + type);
            dumpIrExprTree(sb, e.target, in4);
            break;
        }
        case IrExprKind::MethodCall: {
            const IrExprMethodCall& e = cast<IrExprMethodCall>(expr);
            appendLine(sb, indent + "IrMethodCall(name=" + e.name + ") : " + type);
            dumpIrExprTree(sb, e.target, in4);
            exprs(e.args);
            break;
        }
        case IrExprKind::StructCtor: {
            const IrExprStructCtor& e = cast<IrExprStructCtor>(expr);
            appendLine(sb, indent + "IrStructCtor(name=" + e.name + ") : " + type);
            exprs(e.args);
            break;
        }
        case IrExprKind::StringTemplate:
            appendLine(sb, indent + "IrStringTemplate : String");
            for (const IrTemplatePart& part : cast<IrExprStringTemplate>(expr).parts) {
                if (part.isLiteral) {
                    appendLine(sb, in4 + "Literal(\"" + part.text + "\")");
                } else {
                    appendLine(sb, in4 + "Expr:");
                    dumpIrExprTree(sb, part.expr, in8);
                }
            }
            break;
        case IrExprKind::TupleLit:
            appendLine(sb, indent + "IrTupleLit : " + type);
            exprs(cast<IrExprTupleLit>(expr).elements);
            break;
        case IrExprKind::VariantLit:
            appendLine(sb, indent + "IrVariantLit : " + type);
            exprs(cast<IrExprVariantLit>(expr).elements);
            break;
        case IrExprKind::TupleAccess: {
            const IrExprTupleAccess& e = cast<IrExprTupleAccess>(expr);
            appendLine(sb, indent + "IrTupleAccess(index=" + str(e.index) + ") : " + type);
            dumpIrExprTree(sb, e.target, in4);
            break;
        }
        case IrExprKind::CatchExpr: {
            const IrExprCatchExpr& e = cast<IrExprCatchExpr>(expr);
            appendLine(sb, indent + "IrCatchExpr : " + type);
            dumpIrExprTree(sb, e.expr, in4);
            dumpIrExprTree(sb, e.fallback, in4);
            break;
        }
        case IrExprKind::IfExpr: {
            const IrExprIfExpr& e = cast<IrExprIfExpr>(expr);
            appendLine(sb, indent + "IrIfExpr : " + type);
            dumpIrExprTree(sb, e.condition, in4);
            dumpIrExprTree(sb, e.thenExpr, in4);
            dumpIrExprTree(sb, e.elseExpr, in4);
            break;
        }
        case IrExprKind::SlotPattern: {
            const IrExprSlotPattern& e = cast<IrExprSlotPattern>(expr);
            appendLine(sb, indent + "IrSlotPattern(" + e.slotName + "." + e.variantName + ", bindings=" + listText(e.bindings) + ")");
            break;
        }
        case IrExprKind::Await:
            appendLine(sb, indent + "IrAwait : " + type);
            dumpIrExprTree(sb, cast<IrExprAwait>(expr).value, in4);
            break;
        case IrExprKind::Spread:
            appendLine(sb, indent + "IrSpread");
            dumpIrExprTree(sb, cast<IrExprSpread>(expr).array, in4);
            break;
        case IrExprKind::Lambda:
            appendLine(sb, indent + "IrLambda : " + type);
            for (const IrStmt& s : cast<IrExprLambda>(expr).body) dumpIrStmtTree(sb, s, in4);
            break;
    }
}

}  // namespace

std::string IrProgram::dumpTree() const {
    std::string sb;
    appendLine(sb, "IrProgram");
    if (moduleName) appendLine(sb, "    module: " + *moduleName);
    for (const IrTopLevel& item : items) {
        switch (item.kind()) {
            case IrTopLevelKind::None:
                break;
            case IrTopLevelKind::Global:
                appendLine(sb, "    global:");
                dumpIrStmtTree(sb, cast<IrTopLevelGlobal>(item).stmt, "        ");
                break;
            case IrTopLevelKind::Func: {
                const IrFunction& func = cast<IrTopLevelFunc>(item).function;
                std::vector<std::string> params;
                for (const auto& [n, t] : func.params) params.push_back(n + ": " + toString(t));
                appendLine(sb, "    IrFunction(name=" + func.name + ", params=(" + join(params, ", ") + "), returnType=" + toString(func.returnType) + ")");
                appendLine(sb, "        body:");
                for (const IrStmt& stmt : func.body) dumpIrStmtTree(sb, stmt, "            ");
                break;
            }
            case IrTopLevelKind::Enum: {
                const IrTopLevelEnum& e = cast<IrTopLevelEnum>(item);
                appendLine(sb, "    IrEnum(name=" + e.name + ", variants=" + listText(e.variants) + ")");
                break;
            }
            case IrTopLevelKind::Test: {
                const IrTopLevelTest& t = cast<IrTopLevelTest>(item);
                appendLine(sb, "    IrTest(name=\"" + t.name + "\", method=" + (t.method == TestMethod::All ? "All" : "This") + ")");
                appendLine(sb, "        body:");
                for (const IrStmt& stmt : t.body) dumpIrStmtTree(sb, stmt, "            ");
                break;
            }
            case IrTopLevelKind::Struct: {
                const IrTopLevelStruct& s = cast<IrTopLevelStruct>(item);
                std::vector<std::string> fields;
                for (const IrField& f : s.fields) fields.push_back(f.name + ": " + toString(f.type));
                appendLine(sb, "    IrStruct(name=" + s.name + ", fields=[" + join(fields, ", ") + "])");
                break;
            }
            case IrTopLevelKind::Extern: {
                const IrTopLevelExtern& e = cast<IrTopLevelExtern>(item);
                std::vector<std::string> params;
                for (const auto& [n, t] : e.params) params.push_back(n + ": " + toString(t));
                appendLine(sb, "    IrExtern(name=" + e.name + ", params=(" + join(params, ", ") + "), ret=" + toString(e.returnType) + ")");
                break;
            }
        }
    }
    return trimEnd(sb);
}

// -- Dumps -----------------------------------------------------------------------------------

void dumpValue(Dumper& d, IrBinaryOp v, int) { d.raw(name(v)); }
void dumpValue(Dumper& d, IrUnaryOp v, int) { d.raw(name(v)); }
void dumpValue(Dumper& d, ReactiveLifetime v, int) { d.raw(name(v)); }

void dumpValue(Dumper& d, const IrTemplatePart& v, int ind) {
    if (v.isLiteral) {
        d.open("IrExpr.IrTemplatePart.Literal");
        d.field("text", ind), dumpValue(d, v.text, ind + 2);
    } else {
        d.open("IrExpr.IrTemplatePart.Expr");
        d.field("expr", ind), dumpValue(d, v.expr, ind + 2);
    }
    d.close(ind);
}

void dumpValue(Dumper& d, const IrWhenBranch& v, int ind) {
    d.open("IrWhenBranch");
    d.field("patterns", ind), dumpValue(d, v.patterns, ind + 2);
    d.field("body", ind), dumpValue(d, v.body, ind + 2);
    d.close(ind);
}

void dumpValue(Dumper& d, const IrExpr& v, int ind) {
    int in = ind + 2;
    switch (v.kind()) {
        case IrExprKind::None: d.nil(); return;
        case IrExprKind::UnitLiteral: d.raw("IrExpr.UnitLiteral"); return;
        case IrExprKind::IntLiteral: {
            const IrExprIntLiteral& e = cast<IrExprIntLiteral>(v);
            d.open("IrExpr.IntLiteral");
            d.field("value", ind), dumpValue(d, e.value, in);
            d.field("type", ind), dumpValue(d, e.type, in);
            d.field("text", ind), dumpValue(d, e.text, in);
            break;
        }
        case IrExprKind::DoubleLiteral: {
            const IrExprDoubleLiteral& e = cast<IrExprDoubleLiteral>(v);
            d.open("IrExpr.DoubleLiteral");
            d.field("value", ind), dumpValue(d, e.value, in);
            d.field("type", ind), dumpValue(d, e.type, in);
            d.field("text", ind), dumpValue(d, e.text, in);
            break;
        }
        case IrExprKind::StringLiteral:
            d.open("IrExpr.StringLiteral");
            d.field("value", ind), dumpValue(d, cast<IrExprStringLiteral>(v).value, in);
            break;
        case IrExprKind::EnumLiteral: {
            const IrExprEnumLiteral& e = cast<IrExprEnumLiteral>(v);
            d.open("IrExpr.EnumLiteral");
            d.field("enumName", ind), dumpValue(d, e.enumName, in);
            d.field("variant", ind), dumpValue(d, e.variant, in);
            break;
        }
        case IrExprKind::BoolLiteral:
            d.open("IrExpr.BoolLiteral");
            d.field("value", ind), dumpValue(d, cast<IrExprBoolLiteral>(v).value, in);
            break;
        case IrExprKind::CharLiteral:
            d.open("IrExpr.CharLiteral");
            d.field("value", ind), dumpValue(d, cast<IrExprCharLiteral>(v).value, in);
            break;
        case IrExprKind::Var: {
            const IrExprVar& e = cast<IrExprVar>(v);
            d.open("IrExpr.Var");
            d.field("name", ind), dumpValue(d, e.name, in);
            d.field("type", ind), dumpValue(d, e.type, in);
            break;
        }
        case IrExprKind::Binary: {
            const IrExprBinary& e = cast<IrExprBinary>(v);
            d.open("IrExpr.Binary");
            d.field("left", ind), dumpValue(d, e.left, in);
            d.field("op", ind), dumpValue(d, e.op, in);
            d.field("right", ind), dumpValue(d, e.right, in);
            d.field("type", ind), dumpValue(d, e.type, in);
            break;
        }
        case IrExprKind::Unary: {
            const IrExprUnary& e = cast<IrExprUnary>(v);
            d.open("IrExpr.Unary");
            d.field("op", ind), dumpValue(d, e.op, in);
            d.field("operand", ind), dumpValue(d, e.operand, in);
            d.field("type", ind), dumpValue(d, e.type, in);
            break;
        }
        case IrExprKind::IncDec: {
            const IrExprIncDec& e = cast<IrExprIncDec>(v);
            d.open("IrExpr.IncDec");
            d.field("target", ind), dumpValue(d, IrExpr(e.target), in);
            d.field("delta", ind), dumpValue(d, e.delta, in);
            d.field("prefix", ind), dumpValue(d, e.prefix, in);
            break;
        }
        case IrExprKind::Call: {
            const IrExprCall& e = cast<IrExprCall>(v);
            d.open("IrExpr.Call");
            d.field("name", ind), dumpValue(d, e.name, in);
            d.field("args", ind), dumpValue(d, e.args, in);
            d.field("type", ind), dumpValue(d, e.type, in);
            d.field("receiver", ind), dumpValue(d, e.receiver, in);
            break;
        }
        case IrExprKind::ArrayLiteral: {
            const IrExprArrayLiteral& e = cast<IrExprArrayLiteral>(v);
            d.open("IrExpr.ArrayLiteral");
            d.field("elements", ind), dumpValue(d, e.elements, in);
            d.field("type", ind), dumpValue(d, e.type, in);
            break;
        }
        case IrExprKind::MapLit: {
            const IrExprMapLit& e = cast<IrExprMapLit>(v);
            d.open("IrExpr.MapLit");
            d.field("entries", ind), dumpValue(d, e.entries, in);
            d.field("type", ind), dumpValue(d, e.type, in);
            break;
        }
        case IrExprKind::SetLit: {
            const IrExprSetLit& e = cast<IrExprSetLit>(v);
            d.open("IrExpr.SetLit");
            d.field("elements", ind), dumpValue(d, e.elements, in);
            d.field("type", ind), dumpValue(d, e.type, in);
            break;
        }
        case IrExprKind::Index: {
            const IrExprIndex& e = cast<IrExprIndex>(v);
            d.open("IrExpr.Index");
            d.field("target", ind), dumpValue(d, e.target, in);
            d.field("index", ind), dumpValue(d, e.index, in);
            d.field("type", ind), dumpValue(d, e.type, in);
            break;
        }
        case IrExprKind::Member: {
            const IrExprMember& e = cast<IrExprMember>(v);
            d.open("IrExpr.Member");
            d.field("target", ind), dumpValue(d, e.target, in);
            d.field("name", ind), dumpValue(d, e.name, in);
            d.field("type", ind), dumpValue(d, e.type, in);
            break;
        }
        case IrExprKind::MethodCall: {
            const IrExprMethodCall& e = cast<IrExprMethodCall>(v);
            d.open("IrExpr.MethodCall");
            d.field("target", ind), dumpValue(d, e.target, in);
            d.field("name", ind), dumpValue(d, e.name, in);
            d.field("args", ind), dumpValue(d, e.args, in);
            d.field("type", ind), dumpValue(d, e.type, in);
            break;
        }
        case IrExprKind::StructCtor: {
            const IrExprStructCtor& e = cast<IrExprStructCtor>(v);
            d.open("IrExpr.StructCtor");
            d.field("name", ind), dumpValue(d, e.name, in);
            d.field("fieldNames", ind), dumpValue(d, e.fieldNames, in);
            d.field("args", ind), dumpValue(d, e.args, in);
            d.field("type", ind), dumpValue(d, e.type, in);
            break;
        }
        case IrExprKind::StringTemplate:
            d.open("IrExpr.StringTemplate");
            d.field("parts", ind), dumpValue(d, cast<IrExprStringTemplate>(v).parts, in);
            break;
        case IrExprKind::TupleLit: {
            const IrExprTupleLit& e = cast<IrExprTupleLit>(v);
            d.open("IrExpr.TupleLit");
            d.field("elements", ind), dumpValue(d, e.elements, in);
            d.field("type", ind), dumpValue(d, e.type, in);
            break;
        }
        case IrExprKind::VariantLit: {
            const IrExprVariantLit& e = cast<IrExprVariantLit>(v);
            d.open("IrExpr.VariantLit");
            d.field("elements", ind), dumpValue(d, e.elements, in);
            d.field("type", ind), dumpValue(d, e.type, in);
            break;
        }
        case IrExprKind::TupleAccess: {
            const IrExprTupleAccess& e = cast<IrExprTupleAccess>(v);
            d.open("IrExpr.TupleAccess");
            d.field("target", ind), dumpValue(d, e.target, in);
            d.field("index", ind), dumpValue(d, e.index, in);
            d.field("type", ind), dumpValue(d, e.type, in);
            break;
        }
        case IrExprKind::CatchExpr: {
            const IrExprCatchExpr& e = cast<IrExprCatchExpr>(v);
            d.open("IrExpr.CatchExpr");
            d.field("expr", ind), dumpValue(d, e.expr, in);
            d.field("fallback", ind), dumpValue(d, e.fallback, in);
            d.field("type", ind), dumpValue(d, e.type, in);
            break;
        }
        case IrExprKind::IfExpr: {
            const IrExprIfExpr& e = cast<IrExprIfExpr>(v);
            d.open("IrExpr.IfExpr");
            d.field("condition", ind), dumpValue(d, e.condition, in);
            d.field("thenExpr", ind), dumpValue(d, e.thenExpr, in);
            d.field("elseExpr", ind), dumpValue(d, e.elseExpr, in);
            d.field("type", ind), dumpValue(d, e.type, in);
            break;
        }
        case IrExprKind::NumCast: {
            const IrExprNumCast& e = cast<IrExprNumCast>(v);
            d.open("IrExpr.NumCast");
            d.field("value", ind), dumpValue(d, e.value, in);
            d.field("type", ind), dumpValue(d, e.type, in);
            break;
        }
        case IrExprKind::EnumToString:
            d.open("IrExpr.EnumToString");
            d.field("value", ind), dumpValue(d, cast<IrExprEnumToString>(v).value, in);
            break;
        case IrExprKind::Lambda: {
            const IrExprLambda& e = cast<IrExprLambda>(v);
            d.open("IrExpr.Lambda");
            d.field("params", ind), dumpValue(d, e.params, in);
            d.field("body", ind), dumpValue(d, e.body, in);
            d.field("type", ind), dumpValue(d, e.type, in);
            d.field("byRefCaptures", ind), dumpValue(d, e.byRefCaptures, in);
            d.field("allCapturesByRef", ind), dumpValue(d, e.allCapturesByRef, in);
            d.field("valueCaptures", ind), dumpValue(d, e.valueCaptures, in);
            d.field("cloneCaptures", ind), dumpValue(d, e.cloneCaptures, in);
            d.field("captureInitializers", ind), dumpValue(d, e.captureInitializers, in);
            break;
        }
        case IrExprKind::SlotPattern: {
            const IrExprSlotPattern& e = cast<IrExprSlotPattern>(v);
            d.open("IrExpr.SlotPattern");
            d.field("slotName", ind), dumpValue(d, e.slotName, in);
            d.field("variantName", ind), dumpValue(d, e.variantName, in);
            d.field("bindings", ind), dumpValue(d, e.bindings, in);
            d.field("bindingTypes", ind), dumpValue(d, e.bindingTypes, in);
            break;
        }
        case IrExprKind::Await: {
            const IrExprAwait& e = cast<IrExprAwait>(v);
            d.open("IrExpr.Await");
            d.field("value", ind), dumpValue(d, e.value, in);
            d.field("type", ind), dumpValue(d, e.type, in);
            break;
        }
        case IrExprKind::Spread:
            d.open("IrExpr.Spread");
            d.field("array", ind), dumpValue(d, cast<IrExprSpread>(v).array, in);
            break;
    }
    d.close(ind);
}

void dumpValue(Dumper& d, const IrStmt& v, int ind) {
    int in = ind + 2;
    switch (v.kind()) {
        case IrStmtKind::None: d.nil(); return;
        case IrStmtKind::Exchange: {
            const IrStmtExchange& s = cast<IrStmtExchange>(v);
            d.open("IrStmt.Exchange");
            d.field("left", ind), dumpValue(d, s.left, in);
            d.field("right", ind), dumpValue(d, s.right, in);
            break;
        }
        case IrStmtKind::VarDecl: {
            const IrStmtVarDecl& s = cast<IrStmtVarDecl>(v);
            d.open("IrStmt.VarDecl");
            d.field("name", ind), dumpValue(d, s.name, in);
            d.field("type", ind), dumpValue(d, s.type, in);
            d.field("initializer", ind), dumpValue(d, s.initializer, in);
            d.field("reactiveLifetime", ind), dumpValue(d, s.reactiveLifetime, in);
            d.field("valueMutable", ind), dumpValue(d, s.valueMutable, in);
            d.field("lazy", ind), dumpValue(d, s.lazy, in);
            d.field("ownsValue", ind), dumpValue(d, s.ownsValue, in);
            break;
        }
        case IrStmtKind::FinDecl: {
            const IrStmtFinDecl& s = cast<IrStmtFinDecl>(v);
            d.open("IrStmt.FinDecl");
            d.field("name", ind), dumpValue(d, s.name, in);
            d.field("type", ind), dumpValue(d, s.type, in);
            d.field("initializer", ind), dumpValue(d, s.initializer, in);
            d.field("reactiveLifetime", ind), dumpValue(d, s.reactiveLifetime, in);
            d.field("lazy", ind), dumpValue(d, s.lazy, in);
            d.field("ownsValue", ind), dumpValue(d, s.ownsValue, in);
            break;
        }
        case IrStmtKind::LetDecl: {
            const IrStmtLetDecl& s = cast<IrStmtLetDecl>(v);
            d.open("IrStmt.LetDecl");
            d.field("name", ind), dumpValue(d, s.name, in);
            d.field("type", ind), dumpValue(d, s.type, in);
            d.field("initializer", ind), dumpValue(d, s.initializer, in);
            d.field("reactiveLifetime", ind), dumpValue(d, s.reactiveLifetime, in);
            d.field("lazy", ind), dumpValue(d, s.lazy, in);
            d.field("ownsValue", ind), dumpValue(d, s.ownsValue, in);
            break;
        }
        case IrStmtKind::Assignment: {
            const IrStmtAssignment& s = cast<IrStmtAssignment>(v);
            d.open("IrStmt.Assignment");
            d.field("name", ind), dumpValue(d, s.name, in);
            d.field("value", ind), dumpValue(d, s.value, in);
            break;
        }
        case IrStmtKind::IndexAssign: {
            const IrStmtIndexAssign& s = cast<IrStmtIndexAssign>(v);
            d.open("IrStmt.IndexAssign");
            d.field("target", ind), dumpValue(d, s.target, in);
            d.field("index", ind), dumpValue(d, s.index, in);
            d.field("value", ind), dumpValue(d, s.value, in);
            break;
        }
        case IrStmtKind::MemberAssign: {
            const IrStmtMemberAssign& s = cast<IrStmtMemberAssign>(v);
            d.open("IrStmt.MemberAssign");
            d.field("target", ind), dumpValue(d, s.target, in);
            d.field("name", ind), dumpValue(d, s.name, in);
            d.field("value", ind), dumpValue(d, s.value, in);
            break;
        }
        case IrStmtKind::Return:
            d.open("IrStmt.Return");
            d.field("value", ind), dumpValue(d, cast<IrStmtReturn>(v).value, in);
            break;
        case IrStmtKind::ExprStmt:
            d.open("IrStmt.ExprStmt");
            d.field("expr", ind), dumpValue(d, cast<IrStmtExprStmt>(v).expr, in);
            break;
        case IrStmtKind::If: {
            const IrStmtIf& s = cast<IrStmtIf>(v);
            d.open("IrStmt.If");
            d.field("condition", ind), dumpValue(d, s.condition, in);
            d.field("thenBranch", ind), dumpValue(d, s.thenBranch, in);
            d.field("elseBranch", ind), dumpValue(d, s.elseBranch, in);
            break;
        }
        case IrStmtKind::Scope: {
            const IrStmtScope& s = cast<IrStmtScope>(v);
            d.open("IrStmt.Scope");
            d.field("body", ind), dumpValue(d, s.body, in);
            d.field("label", ind), dumpValue(d, s.label, in);
            break;
        }
        case IrStmtKind::Assert: {
            const IrStmtAssert& s = cast<IrStmtAssert>(v);
            d.open("IrStmt.Assert");
            d.field("condition", ind), dumpValue(d, s.condition, in);
            d.field("message", ind), dumpValue(d, s.message, in);
            break;
        }
        case IrStmtKind::Trace: {
            const IrStmtTrace& s = cast<IrStmtTrace>(v);
            d.open("IrStmt.Trace");
            d.field("level", ind), dumpValue(d, s.level, in);
            d.field("message", ind), dumpValue(d, s.message, in);
            d.field("variants", ind), dumpValue(d, s.variants, in);
            d.field("direct", ind), dumpValue(d, s.direct, in);
            d.field("showLevel", ind), dumpValue(d, s.showLevel, in);
            if (s.toStderr) d.field("toStderr", ind), dumpValue(d, s.toStderr, in);
            d.field("displayLevel", ind), dumpValue(d, s.displayLevel, in);
            break;
        }
        case IrStmtKind::While: {
            const IrStmtWhile& s = cast<IrStmtWhile>(v);
            d.open("IrStmt.While");
            d.field("condition", ind), dumpValue(d, s.condition, in);
            d.field("body", ind), dumpValue(d, s.body, in);
            d.field("label", ind), dumpValue(d, s.label, in);
            break;
        }
        case IrStmtKind::For: {
            const IrStmtFor& s = cast<IrStmtFor>(v);
            d.open("IrStmt.For");
            d.field("counter", ind), dumpValue(d, s.counter, in);
            d.field("start", ind), dumpValue(d, s.start, in);
            d.field("end", ind), dumpValue(d, s.end, in);
            d.field("inclusive", ind), dumpValue(d, s.inclusive, in);
            d.field("body", ind), dumpValue(d, s.body, in);
            d.field("step", ind), dumpValue(d, s.step, in);
            d.field("descending", ind), dumpValue(d, s.descending, in);
            d.field("label", ind), dumpValue(d, s.label, in);
            d.field("indexName", ind), dumpValue(d, s.indexName, in);
            break;
        }
        case IrStmtKind::Loop: {
            const IrStmtLoop& s = cast<IrStmtLoop>(v);
            d.open("IrStmt.Loop");
            d.field("body", ind), dumpValue(d, s.body, in);
            d.field("label", ind), dumpValue(d, s.label, in);
            break;
        }
        case IrStmtKind::Break:
            d.open("IrStmt.Break");
            d.field("label", ind), dumpValue(d, cast<IrStmtBreak>(v).label, in);
            break;
        case IrStmtKind::Continue:
            d.open("IrStmt.Continue");
            d.field("label", ind), dumpValue(d, cast<IrStmtContinue>(v).label, in);
            break;
        case IrStmtKind::When: {
            const IrStmtWhen& s = cast<IrStmtWhen>(v);
            d.open("IrStmt.When");
            d.field("scrutinee", ind), dumpValue(d, s.scrutinee, in);
            d.field("branches", ind), dumpValue(d, s.branches, in);
            d.field("elseBranch", ind), dumpValue(d, s.elseBranch, in);
            break;
        }
        case IrStmtKind::Throw:
            d.open("IrStmt.Throw");
            d.field("value", ind), dumpValue(d, cast<IrStmtThrow>(v).value, in);
            break;
        case IrStmtKind::Try: {
            const IrStmtTry& s = cast<IrStmtTry>(v);
            d.open("IrStmt.Try");
            d.field("body", ind), dumpValue(d, s.body, in);
            d.field("catchName", ind), dumpValue(d, s.catchName, in);
            d.field("catchBody", ind), dumpValue(d, s.catchBody, in);
            break;
        }
        case IrStmtKind::Defer: {
            const IrStmtDefer& s = cast<IrStmtDefer>(v);
            d.open("IrStmt.Defer");
            d.field("body", ind), dumpValue(d, s.body, in);
            d.field("onFail", ind), dumpValue(d, s.onFail, in);
            d.field("suppress", ind), dumpValue(d, s.suppress, in);
            break;
        }
        case IrStmtKind::Effect: {
            const IrStmtEffect& s = cast<IrStmtEffect>(v);
            d.open("IrStmt.Effect");
            d.field("id", ind), dumpValue(d, s.id, in);
            d.field("dependencies", ind), dumpValue(d, s.dependencies, in);
            d.field("body", ind), dumpValue(d, s.body, in);
            d.field("automatic", ind), dumpValue(d, s.automatic, in);
            d.field("condition", ind), dumpValue(d, s.condition, in);
            break;
        }
        case IrStmtKind::Yield:
            d.open("IrStmt.Yield");
            d.field("value", ind), dumpValue(d, cast<IrStmtYield>(v).value, in);
            break;
        case IrStmtKind::ForEach: {
            const IrStmtForEach& s = cast<IrStmtForEach>(v);
            d.open("IrStmt.ForEach");
            d.field("elem", ind), dumpValue(d, s.elem, in);
            d.field("iterable", ind), dumpValue(d, s.iterable, in);
            d.field("body", ind), dumpValue(d, s.body, in);
            d.field("indexName", ind), dumpValue(d, s.indexName, in);
            d.field("label", ind), dumpValue(d, s.label, in);
            break;
        }
    }
    d.close(ind);
}

void dumpValue(Dumper& d, const IrFunction& v, int ind) {
    int in = ind + 2;
    d.open("IrFunction");
    d.field("name", ind), dumpValue(d, v.name, in);
    d.field("params", ind), dumpValue(d, v.params, in);
    d.field("returnType", ind), dumpValue(d, v.returnType, in);
    d.field("body", ind), dumpValue(d, v.body, in);
    d.field("refParams", ind), dumpValue(d, v.refParams, in);
    d.field("shownParams", ind), dumpValue(d, v.shownParams, in);
    d.field("isTask", ind), dumpValue(d, v.isTask, in);
    d.field("isUnsafe", ind), dumpValue(d, v.isUnsafe, in);
    d.field("isFailable", ind), dumpValue(d, v.isFailable, in);
    d.field("isReactive", ind), dumpValue(d, v.isReactive, in);
    d.field("isLibrary", ind), dumpValue(d, v.isLibrary, in);
    d.field("exclusiveParams", ind), dumpValue(d, v.exclusiveParams, in);
    if (!v.placeParams.empty()) d.field("placeParams", ind), dumpValue(d, v.placeParams, in);
    d.field("variadicParam", ind), dumpValue(d, v.variadicParam, in);
    d.field("isPrecompiled", ind), dumpValue(d, v.isPrecompiled, in);
    d.close(ind);
}

void dumpValue(Dumper& d, const IrField& v, int ind) {
    int in = ind + 2;
    d.open("IrField");
    d.field("name", ind), dumpValue(d, v.name, in);
    d.field("type", ind), dumpValue(d, v.type, in);
    d.field("mutable", ind), dumpValue(d, v.mutable_, in);
    d.field("ownsValue", ind), dumpValue(d, v.ownsValue, in);
    d.field("ownershipType", ind), dumpValue(d, v.ownershipType, in);
    d.close(ind);
}

void dumpValue(Dumper& d, const IrSpecMethod& v, int ind) {
    int in = ind + 2;
    d.open("IrSpecMethod");
    d.field("name", ind), dumpValue(d, v.name, in);
    d.field("paramTypes", ind), dumpValue(d, v.paramTypes, in);
    d.field("returnType", ind), dumpValue(d, v.returnType, in);
    if (!v.placeParams.empty()) d.field("placeParams", ind), dumpValue(d, v.placeParams, in);
    if (v.isFailable) d.field("isFailable", ind), dumpValue(d, v.isFailable, in);
    d.close(ind);
}

void dumpValue(Dumper& d, const IrSpecImpl& v, int ind) {
    int in = ind + 2;
    d.open("IrSpecImpl");
    d.field("typeName", ind), dumpValue(d, v.typeName, in);
    d.field("methodFuncs", ind), dumpValue(d, v.methodFuncs, in);
    d.close(ind);
}

void dumpValue(Dumper& d, const IrSpecTable& v, int ind) {
    int in = ind + 2;
    d.open("IrSpecTable");
    d.field("specName", ind), dumpValue(d, v.specName, in);
    d.field("methods", ind), dumpValue(d, v.methods, in);
    d.field("impls", ind), dumpValue(d, v.impls, in);
    d.close(ind);
}

void dumpValue(Dumper& d, const IrTopLevel& v, int ind) {
    int in = ind + 2;
    switch (v.kind()) {
        case IrTopLevelKind::None: d.nil(); return;
        case IrTopLevelKind::Global: {
            const IrTopLevelGlobal& t = cast<IrTopLevelGlobal>(v);
            d.open("IrTopLevel.Global");
            d.field("stmt", ind), dumpValue(d, t.stmt, in);
            d.field("exportName", ind), dumpValue(d, t.exportName, in);
            break;
        }
        case IrTopLevelKind::Func:
            d.open("IrTopLevel.Func");
            d.field("function", ind), dumpValue(d, cast<IrTopLevelFunc>(v).function, in);
            break;
        case IrTopLevelKind::Enum: {
            const IrTopLevelEnum& t = cast<IrTopLevelEnum>(v);
            d.open("IrTopLevel.Enum");
            d.field("name", ind), dumpValue(d, t.name, in);
            d.field("variants", ind), dumpValue(d, t.variants, in);
            break;
        }
        case IrTopLevelKind::Test: {
            const IrTopLevelTest& t = cast<IrTopLevelTest>(v);
            d.open("IrTopLevel.Test");
            d.field("name", ind), dumpValue(d, t.name, in);
            d.field("body", ind), dumpValue(d, t.body, in);
            d.field("method", ind), dumpValue(d, t.method, in);
            break;
        }
        case IrTopLevelKind::Struct: {
            const IrTopLevelStruct& t = cast<IrTopLevelStruct>(v);
            d.open("IrTopLevel.Struct");
            d.field("name", ind), dumpValue(d, t.name, in);
            d.field("fields", ind), dumpValue(d, t.fields, in);
            d.field("namespace", ind), dumpValue(d, t.namespace_, in);
            d.field("typeParams", ind), dumpValue(d, t.typeParams, in);
            d.field("typeParamSlots", ind), dumpValue(d, t.typeParamSlots, in);
            d.field("isUnion", ind), dumpValue(d, t.isUnion, in);
            break;
        }
        case IrTopLevelKind::Extern: {
            const IrTopLevelExtern& t = cast<IrTopLevelExtern>(v);
            d.open("IrTopLevel.Extern");
            d.field("name", ind), dumpValue(d, t.name, in);
            d.field("params", ind), dumpValue(d, t.params, in);
            d.field("returnType", ind), dumpValue(d, t.returnType, in);
            d.field("foreign", ind), dumpValue(d, t.foreign, in);
            break;
        }
    }
    d.close(ind);
}

void dumpValue(Dumper& d, const IrProgram& v, int ind) {
    int in = ind + 2;
    d.open("IrProgram");
    d.field("moduleName", ind), dumpValue(d, v.moduleName, in);
    d.field("items", ind), dumpValue(d, v.items, in);
    d.field("specTables", ind), dumpValue(d, v.specTables, in);
    d.field("sourceNames", ind), dumpValue(d, v.sourceNames, in);
    d.field("ownedSlots", ind), dumpValue(d, v.ownedSlots, in);
    d.close(ind);
}

}  // namespace azora
