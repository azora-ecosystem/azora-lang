// The IR optimizer and the integer semantics it folds with.
//
// Passes: constantFold - evaluate constant binary/unary expressions;
// constantPropagation - replace variable reads with known constant values;
// deadCodeElimination - remove unreachable code after returns; and
// unusedSymbolElimination. shakeLibrary runs in every build.
#include "ir/ir_optimizer.h"

#include "base/text.h"
#include "ir/mangling.h"

#include <algorithm>
#include <deque>

namespace azora {

int64_t wrapInteger(const IrType& type, int64_t value) {
    const IrTypeInteger* integer = irAs<IrTypeInteger>(type);
    if (!integer) return value;
    if (integer->bits >= 64) return value;
    uint64_t mask = ((uint64_t)1 << integer->bits) - 1;
    uint64_t bits = (uint64_t)value & mask;
    if (integer->isSigned && (bits & ((uint64_t)1 << (integer->bits - 1))) != 0) return (int64_t)(bits | ~mask);
    return (int64_t)bits;
}

namespace {

template <class T>
std::vector<IrStmt> mapStmts(const std::vector<IrStmt>& stmts, T&& f) {
    std::vector<IrStmt> out;
    out.reserve(stmts.size());
    for (const IrStmt& s : stmts) out.push_back(f(s));
    return out;
}

/** Whether a value of [type] holds a real number, itself or in what it is made of. */
bool mentionsReal(const IrType& type) {
    switch (type.kind()) {
        case IrTypeKind::Half:
        case IrTypeKind::Float:
        case IrTypeKind::Double:
        case IrTypeKind::Quad: return true;
        case IrTypeKind::Vector: return mentionsReal(irCast<IrTypeVector>(type).element);
        case IrTypeKind::Array: return mentionsReal(irCast<IrTypeArray>(type).element);
        case IrTypeKind::Set: return mentionsReal(irCast<IrTypeSet>(type).element);
        case IrTypeKind::Map: return mentionsReal(irCast<IrTypeMap>(type).key) || mentionsReal(irCast<IrTypeMap>(type).value);
        case IrTypeKind::Nullable: return mentionsReal(irCast<IrTypeNullable>(type).inner);
        case IrTypeKind::Pointer: return mentionsReal(irCast<IrTypePointer>(type).inner);
        case IrTypeKind::Tuple:
            for (const IrType& element : irCast<IrTypeTuple>(type).elements) {
                if (mentionsReal(element)) return true;
            }
            return false;
        case IrTypeKind::Named:
            for (const IrType& arg : irCast<IrTypeNamed>(type).args) {
                if (mentionsReal(arg)) return true;
            }
            return false;
        default: return false;
    }
}

/**
 * Whether [expr] writes a real number as text - printed, interpolated, added to
 * a String, or a vector's lanes written - which the compiled targets do through
 * Intrinsics::DOUBLE_TEXT and FLOAT_TEXT.
 */
bool writesRealText(const IrExpr& expr) {
    auto real = [](const IrExpr& e) { return mentionsReal(typeOf(e)); };
    switch (expr.kind()) {
        case IrExprKind::Call: {
            const IrExprCall& call = cast<IrExprCall>(expr);
            bool writes = call.name == Intrinsics::SIMD_TEXT || symbolDenotes(call.name, "print") ||
                          symbolDenotes(call.name, "println") || symbolDenotes(call.name, "toString");
            return writes && std::any_of(call.args.begin(), call.args.end(), real);
        }
        case IrExprKind::MethodCall: {
            const IrExprMethodCall& call = cast<IrExprMethodCall>(expr);
            return call.name == "toString" && real(call.target);
        }
        case IrExprKind::StringTemplate:
            for (const IrTemplatePart& part : cast<IrExprStringTemplate>(expr).parts) {
                if (!part.isLiteral && real(part.expr)) return true;
            }
            return false;
        case IrExprKind::Binary: {
            const IrExprBinary& binary = cast<IrExprBinary>(expr);
            return binary.op == IrBinaryOp::ADD && irIs<IrTypeString>(typeOf(expr)) && (real(binary.left) || real(binary.right));
        }
        default: return false;
    }
}

OrderedSet<std::string> plusAll(OrderedSet<std::string> a, const OrderedSet<std::string>& b) {
    for (const std::string& s : b) a.add(s);
    return a;
}

/** 64-bit division: MIN / -1 wraps to MIN. */
int64_t wrappingDiv(int64_t a, int64_t b) { return b == -1 ? (int64_t)(0 - (uint64_t)a) : a / b; }
/** 64-bit remainder: MIN % -1 is 0. */
int64_t wrappingRem(int64_t a, int64_t b) { return b == -1 ? 0 : a % b; }

}  // namespace

OrderedMap<std::string, IrOptimizer::Demand> IrOptimizer::demandsOf(const IrProgram& program, const OrderedSet<std::string>& precompiled) {
    OrderedMap<std::string, const IrFunction*> functions;
    OrderedSet<std::string> declared;
    for (const IrTopLevel& item : program.items) {
        if (const IrTopLevelFunc* f = as<IrTopLevelFunc>(item)) declared.add(f->function.name);
        const IrTopLevelGlobal* g = as<IrTopLevelGlobal>(item);
        if (std::optional<std::string> name = g ? declaredName(g->stmt) : std::nullopt) declared.add(*name);
    }
    for (const IrFunction* f : program.functions()) {
        if (precompiled.contains(f->name)) functions.set(f->name, f);
    }
    OrderedMap<std::string, std::pair<OrderedSet<std::string>, ImplicitUses>> direct;
    ImplicitUses* savedSink = implicitSink;
    // A local does not ask for the function a program may have by its name.
    declaredNames = &declared;
    for (const auto& [name, function] : functions) {
        ImplicitUses uses;
        implicitSink = &uses;
        OrderedSet<std::string> refs = collectReferencedNames(function->body);
        direct.set(name, {refs, uses});
    }
    implicitSink = savedSink;
    declaredNames = nullptr;
    OrderedMap<std::string, Demand> result;
    for (const auto& [name, function] : functions) {
        Demand demand;
        OrderedSet<std::string> seen;
        std::deque<std::string> work{name};
        while (!work.empty()) {
            std::string next = work.front();
            work.pop_front();
            if (!seen.add(next)) continue;
            const auto* entry = direct.get(next);
            if (!entry) continue;
            for (const std::string& m : entry->second.members) demand.members.add(m);
            for (const std::string& o : entry->second.operators) demand.operators.add(o);
            for (const std::string& t : entry->second.types) demand.types.add(t);
            for (const std::string& ref : entry->first) {
                if (functions.contains(ref)) work.push_back(ref);
                else demand.names.add(ref);
            }
        }
        result.set(name, demand);
    }
    return result;
}

IrProgram IrOptimizer::optimize(const IrProgram& program) {
    borrowedParams.clear();
    for (const IrTopLevel& item : program.items) {
        if (const IrTopLevelFunc* f = as<IrTopLevelFunc>(item)) {
            OrderedSet<int32_t> params = f->function.refParams;
            for (int32_t i : f->function.exclusiveParams) params.add(i);
            borrowedParams.set(f->function.name, params);
        }
    }
    IrProgram result = program;
    result = constantFold(result);
    result = constantPropagation(result);
    result = deadCodeElimination(result);
    result = unusedSymbolElimination(result);
    return result;
}

// -- Pass 1: constant folding ------------------------------------------------------------------

IrProgram IrOptimizer::constantFold(const IrProgram& program) {
    IrProgram out = program;
    for (IrTopLevel& item : out.items) {
        if (const IrTopLevelGlobal* g = as<IrTopLevelGlobal>(item)) {
            IrTopLevelGlobal c = *g;
            c.stmt = foldStmt(c.stmt);
            item = make(*arena, std::move(c));
        } else if (const IrTopLevelFunc* f = as<IrTopLevelFunc>(item)) {
            IrFunction function = f->function;
            function.body = foldStmts(function.body);
            item = make(*arena, IrTopLevelFunc{std::move(function)});
        } else if (const IrTopLevelTest* t = as<IrTopLevelTest>(item)) {
            IrTopLevelTest c = *t;
            c.body = foldStmts(c.body);
            item = make(*arena, std::move(c));
        }
    }
    return out;
}

std::vector<IrStmt> IrOptimizer::foldStmts(const std::vector<IrStmt>& stmts) {
    return mapStmts(stmts, [&](const IrStmt& s) { return foldStmt(s); });
}

IrStmt IrOptimizer::foldStmt(const IrStmt& stmt) {
    Arena& a = *arena;
    switch (stmt.kind()) {
        case IrStmtKind::None: return stmt;
        case IrStmtKind::VarDecl: {
            IrStmtVarDecl c = cast<IrStmtVarDecl>(stmt);
            c.initializer = foldExpr(c.initializer);
            return make(a, std::move(c));
        }
        case IrStmtKind::FinDecl: {
            IrStmtFinDecl c = cast<IrStmtFinDecl>(stmt);
            c.initializer = foldExpr(c.initializer);
            return make(a, std::move(c));
        }
        case IrStmtKind::LetDecl: {
            IrStmtLetDecl c = cast<IrStmtLetDecl>(stmt);
            c.initializer = foldExpr(c.initializer);
            return make(a, std::move(c));
        }
        case IrStmtKind::Assignment: {
            IrStmtAssignment c = cast<IrStmtAssignment>(stmt);
            c.value = foldExpr(c.value);
            return make(a, std::move(c));
        }
        case IrStmtKind::Return: {
            IrStmtReturn c = cast<IrStmtReturn>(stmt);
            if (c.value) c.value = foldExpr(c.value);
            return make(a, std::move(c));
        }
        case IrStmtKind::ExprStmt: {
            IrStmtExprStmt c = cast<IrStmtExprStmt>(stmt);
            c.expr = foldExpr(c.expr);
            return make(a, std::move(c));
        }
        case IrStmtKind::If: {
            IrStmtIf c = cast<IrStmtIf>(stmt);
            c.condition = foldExpr(c.condition);
            c.thenBranch = foldStmts(c.thenBranch);
            if (c.elseBranch) c.elseBranch = foldStmts(*c.elseBranch);
            return make(a, std::move(c));
        }
        case IrStmtKind::Scope: {
            IrStmtScope c = cast<IrStmtScope>(stmt);
            c.body = foldStmts(c.body);
            return make(a, std::move(c));
        }
        case IrStmtKind::Assert: {
            IrStmtAssert c = cast<IrStmtAssert>(stmt);
            c.condition = foldExpr(c.condition);
            c.message = foldExpr(c.message);
            return make(a, std::move(c));
        }
        case IrStmtKind::Trace: {
            IrStmtTrace c = cast<IrStmtTrace>(stmt);
            c.level = foldExpr(c.level);
            c.message = foldExpr(c.message);
            return make(a, std::move(c));
        }
        case IrStmtKind::While: {
            IrStmtWhile c = cast<IrStmtWhile>(stmt);
            c.condition = foldExpr(c.condition);
            c.body = foldStmts(c.body);
            return make(a, std::move(c));
        }
        case IrStmtKind::For: {
            IrStmtFor c = cast<IrStmtFor>(stmt);
            c.start = foldExpr(c.start);
            c.end = foldExpr(c.end);
            if (c.step) c.step = foldExpr(c.step);
            c.body = foldStmts(c.body);
            return make(a, std::move(c));
        }
        case IrStmtKind::Loop: {
            IrStmtLoop c = cast<IrStmtLoop>(stmt);
            c.body = foldStmts(c.body);
            return make(a, std::move(c));
        }
        case IrStmtKind::Break:
        case IrStmtKind::Continue:
        case IrStmtKind::Exchange:
            return stmt;
        case IrStmtKind::IndexAssign: {
            IrStmtIndexAssign c = cast<IrStmtIndexAssign>(stmt);
            c.target = foldExpr(c.target);
            c.index = foldExpr(c.index);
            c.value = foldExpr(c.value);
            return make(a, std::move(c));
        }
        case IrStmtKind::MemberAssign: {
            IrStmtMemberAssign c = cast<IrStmtMemberAssign>(stmt);
            c.target = foldExpr(c.target);
            c.value = foldExpr(c.value);
            return make(a, std::move(c));
        }
        case IrStmtKind::Yield: {
            IrStmtYield c = cast<IrStmtYield>(stmt);
            c.value = foldExpr(c.value);
            return make(a, std::move(c));
        }
        case IrStmtKind::When: {
            IrStmtWhen c = cast<IrStmtWhen>(stmt);
            c.scrutinee = foldExpr(c.scrutinee);
            for (IrWhenBranch& b : c.branches) {
                for (IrExpr& p : b.patterns) p = foldExpr(p);
                b.body = foldStmts(b.body);
            }
            if (c.elseBranch) c.elseBranch = foldStmts(*c.elseBranch);
            return make(a, std::move(c));
        }
        case IrStmtKind::Throw: {
            IrStmtThrow c = cast<IrStmtThrow>(stmt);
            c.value = foldExpr(c.value);
            return make(a, std::move(c));
        }
        case IrStmtKind::Try: {
            IrStmtTry c = cast<IrStmtTry>(stmt);
            c.body = foldStmts(c.body);
            if (c.catchBody) c.catchBody = foldStmts(*c.catchBody);
            return make(a, std::move(c));
        }
        case IrStmtKind::Defer: {
            IrStmtDefer c = cast<IrStmtDefer>(stmt);
            c.body = foldStmts(c.body);
            return make(a, std::move(c));
        }
        case IrStmtKind::Effect: {
            IrStmtEffect c = cast<IrStmtEffect>(stmt);
            c.body = foldStmts(c.body);
            return make(a, std::move(c));
        }
        case IrStmtKind::ForEach: {
            IrStmtForEach c = cast<IrStmtForEach>(stmt);
            c.iterable = foldExpr(c.iterable);
            c.body = foldStmts(c.body);
            return make(a, std::move(c));
        }
    }
    return stmt;
}

IrExpr IrOptimizer::foldExpr(const IrExpr& expr) {
    Arena& a = *arena;
    switch (expr.kind()) {
        case IrExprKind::IfExpr: {
            const IrExprIfExpr& e = cast<IrExprIfExpr>(expr);
            IrExpr condition = foldExpr(e.condition);
            IrExpr thenExpr = foldExpr(e.thenExpr);
            IrExpr elseExpr = foldExpr(e.elseExpr);
            if (const IrExprBoolLiteral* b = as<IrExprBoolLiteral>(condition)) return b->value ? thenExpr : elseExpr;
            IrExprIfExpr c = e;
            c.condition = condition, c.thenExpr = thenExpr, c.elseExpr = elseExpr;
            return make(a, std::move(c));
        }
        case IrExprKind::Binary: {
            const IrExprBinary& e = cast<IrExprBinary>(expr);
            IrExpr left = foldExpr(e.left);
            IrExpr right = foldExpr(e.right);
            if (IrExpr folded = tryFoldBinary(left, e.op, right, e.type)) return folded;
            IrExprBinary c = e;
            c.left = left, c.right = right;
            return make(a, std::move(c));
        }
        case IrExprKind::Unary: {
            const IrExprUnary& e = cast<IrExprUnary>(expr);
            IrExpr operand = foldExpr(e.operand);
            if (IrExpr folded = tryFoldUnary(e.op, operand, e.type)) return folded;
            IrExprUnary c = e;
            c.operand = operand;
            return make(a, std::move(c));
        }
        case IrExprKind::IncDec: return expr;
        case IrExprKind::Call: {
            IrExprCall c = cast<IrExprCall>(expr);
            for (IrExpr& arg : c.args) arg = foldExpr(arg);
            if (c.receiver) c.receiver = foldExpr(c.receiver);
            return make(a, std::move(c));
        }
        default:
            return expr;
    }
}

IrExpr IrOptimizer::tryFoldBinary(const IrExpr& left, IrBinaryOp op, const IrExpr& right, const IrType& resultType) {
    Arena& a = *arena;
    auto intLit = [&](int64_t v) -> IrExpr { return make(a, IrExprIntLiteral{wrapInteger(resultType, v), resultType, std::nullopt}); };
    auto boolLit = [&](bool v) -> IrExpr { return make(a, IrExprBoolLiteral{v}); };
    auto doubleLit = [&](double v) -> IrExpr { return make(a, IrExprDoubleLiteral{v, resultType, std::nullopt}); };
    const IrExprIntLiteral* li = as<IrExprIntLiteral>(left);
    const IrExprIntLiteral* ri = as<IrExprIntLiteral>(right);
    if (li && ri) {
        // Comparisons have Bool result type; signedness and literal width still belong to their operands.
        IrType types[] = {resultType, li->type, ri->type};
        for (const IrType& t : types) {
            const IrTypeInteger* i = irAs<IrTypeInteger>(t);
            if (i && i->bits > 64) return IrExpr{};
        }
        bool isUnsigned = false;
        for (const IrType& t : types) {
            const IrTypeInteger* i = irAs<IrTypeInteger>(t);
            isUnsigned = isUnsigned || (i && !i->isSigned) || irIs<IrTypeUSize>(t);
        }
        if (isUnsigned && (op == IrBinaryOp::DIV || op == IrBinaryOp::MOD || op == IrBinaryOp::LT || op == IrBinaryOp::LTE ||
                           op == IrBinaryOp::GT || op == IrBinaryOp::GTE)) {
            return IrExpr{};
        }
        int64_t l = li->value, r = ri->value;
        switch (op) {
            case IrBinaryOp::ADD: return intLit((int64_t)((uint64_t)l + (uint64_t)r));
            case IrBinaryOp::SUB: return intLit((int64_t)((uint64_t)l - (uint64_t)r));
            case IrBinaryOp::MUL: return intLit((int64_t)((uint64_t)l * (uint64_t)r));
            case IrBinaryOp::DIV: return r != 0 ? intLit(wrappingDiv(l, r)) : IrExpr{};
            case IrBinaryOp::MOD: return r != 0 ? intLit(wrappingRem(l, r)) : IrExpr{};
            case IrBinaryOp::EQ: return boolLit(l == r);
            case IrBinaryOp::NEQ: return boolLit(l != r);
            case IrBinaryOp::LT: return boolLit(l < r);
            case IrBinaryOp::LTE: return boolLit(l <= r);
            case IrBinaryOp::GT: return boolLit(l > r);
            case IrBinaryOp::GTE: return boolLit(l >= r);
            default: return IrExpr{};
        }
    }
    const IrExprDoubleLiteral* ld = as<IrExprDoubleLiteral>(left);
    const IrExprDoubleLiteral* rd = as<IrExprDoubleLiteral>(right);
    // A Quad holds more digits than what is in hand here, so its arithmetic is left to the program.
    if (ld && rd && !irIs<IrTypeQuad>(ld->type) && !irIs<IrTypeQuad>(rd->type)) {
        double l = ld->value, r = rd->value;
        switch (op) {
            case IrBinaryOp::ADD: return doubleLit(l + r);
            case IrBinaryOp::SUB: return doubleLit(l - r);
            case IrBinaryOp::MUL: return doubleLit(l * r);
            case IrBinaryOp::DIV: return doubleLit(l / r);
            case IrBinaryOp::EQ: return boolLit(l == r);
            case IrBinaryOp::NEQ: return boolLit(l != r);
            case IrBinaryOp::LT: return boolLit(l < r);
            case IrBinaryOp::LTE: return boolLit(l <= r);
            case IrBinaryOp::GT: return boolLit(l > r);
            case IrBinaryOp::GTE: return boolLit(l >= r);
            default: return IrExpr{};
        }
    }
    const IrExprBoolLiteral* lb = as<IrExprBoolLiteral>(left);
    const IrExprBoolLiteral* rb = as<IrExprBoolLiteral>(right);
    if (lb && rb) {
        switch (op) {
            case IrBinaryOp::AND: return boolLit(lb->value && rb->value);
            case IrBinaryOp::OR: return boolLit(lb->value || rb->value);
            case IrBinaryOp::EQ: return boolLit(lb->value == rb->value);
            case IrBinaryOp::NEQ: return boolLit(lb->value != rb->value);
            default: return IrExpr{};
        }
    }
    return IrExpr{};
}

IrExpr IrOptimizer::tryFoldUnary(IrUnaryOp op, const IrExpr& operand, const IrType& resultType) {
    Arena& a = *arena;
    if (op == IrUnaryOp::NEG) {
        if (const IrExprIntLiteral* i = as<IrExprIntLiteral>(operand)) {
            return make(a, IrExprIntLiteral{wrapInteger(resultType, (int64_t)(0 - (uint64_t)i->value)), resultType, std::nullopt});
        }
        if (const IrExprDoubleLiteral* d = as<IrExprDoubleLiteral>(operand)) {
            std::optional<std::string> text;
            if (d->text) text = startsWith(*d->text, "-") ? d->text->substr(1) : "-" + *d->text;
            return make(a, IrExprDoubleLiteral{-d->value, resultType, std::move(text)});
        }
    }
    if (op == IrUnaryOp::NOT) {
        if (const IrExprBoolLiteral* b = as<IrExprBoolLiteral>(operand)) return make(a, IrExprBoolLiteral{!b->value});
    }
    return IrExpr{};
}

// -- Pass 2: constant propagation --------------------------------------------------------------

IrProgram IrOptimizer::constantPropagation(const IrProgram& program) {
    OrderedMap<std::string, IrExpr> globalConstants;
    IrProgram out = program;
    for (IrTopLevel& item : out.items) {
        if (const IrTopLevelGlobal* g = as<IrTopLevelGlobal>(item)) {
            IrTopLevelGlobal c = *g;
            c.stmt = propagateStmts({g->stmt}, globalConstants).front();
            item = make(*arena, std::move(c));
        } else if (const IrTopLevelFunc* f = as<IrTopLevelFunc>(item)) {
            item = make(*arena, IrTopLevelFunc{propagateInFunction(f->function)});
        } else if (const IrTopLevelTest* t = as<IrTopLevelTest>(item)) {
            IrTopLevelTest c = *t;
            OrderedMap<std::string, IrExpr> constants;
            c.body = propagateStmts(t->body, constants);
            item = make(*arena, std::move(c));
        }
    }
    return out;
}

IrFunction IrOptimizer::propagateInFunction(const IrFunction& func) {
    OrderedMap<std::string, IrExpr> constants;
    IrFunction out = func;
    out.body = propagateStmts(func.body, constants);
    return out;
}

std::vector<IrStmt> IrOptimizer::propagateStmts(const std::vector<IrStmt>& stmts, OrderedMap<std::string, IrExpr>& constants) {
    Arena& a = *arena;
    std::vector<IrStmt> out;
    out.reserve(stmts.size());
    auto fp = [&](const IrExpr& e) { return foldExpr(propagateExpr(e, constants)); };
    for (const IrStmt& stmt : stmts) {
        // An increment's target remains a storage location.
        forEachIncrement(stmt, [&](const IrExprIncDec& inc) { constants.remove(inc.target->name); });
        invalidate(constants, collectExchanged(stmt));
        // A borrowed argument is storage the callee may write.
        invalidate(constants, borrowedArguments(stmt));
        // A closure that captures by reference may write the original binding.
        forEachLambda(stmt, [&](const IrExprLambda& lambda) {
            for (const std::string& n : lambda.byRefCaptures) constants.remove(n);
        });
        auto declare = [&](const std::string& name, const IrType& type, const IrExpr& initializer,
                           const std::optional<ReactiveLifetime>& lifetime, bool lazy) {
            // A lazy value is worked out where it is first read, from what the variables hold by then.
            IrExpr folded = foldExpr(lazy ? initializer : propagateExpr(initializer, constants));
            if (isConstant(folded) && !lifetime && keepsItsType(type, folded)) constants.set(name, folded);
            else constants.remove(name);
            return folded;
        };
        switch (stmt.kind()) {
            case IrStmtKind::None: out.push_back(stmt); break;
            case IrStmtKind::VarDecl: {
                IrStmtVarDecl c = cast<IrStmtVarDecl>(stmt);
                c.initializer = declare(c.name, c.type, c.initializer, c.reactiveLifetime, c.lazy);
                out.push_back(make(a, std::move(c)));
                break;
            }
            case IrStmtKind::FinDecl: {
                IrStmtFinDecl c = cast<IrStmtFinDecl>(stmt);
                c.initializer = declare(c.name, c.type, c.initializer, c.reactiveLifetime, c.lazy);
                out.push_back(make(a, std::move(c)));
                break;
            }
            case IrStmtKind::LetDecl: {
                IrStmtLetDecl c = cast<IrStmtLetDecl>(stmt);
                c.initializer = declare(c.name, c.type, c.initializer, c.reactiveLifetime, c.lazy);
                out.push_back(make(a, std::move(c)));
                break;
            }
            case IrStmtKind::Assignment: {
                IrStmtAssignment c = cast<IrStmtAssignment>(stmt);
                IrExpr folded = fp(c.value);
                if (isConstant(folded)) constants.set(c.name, folded);
                else constants.remove(c.name);
                c.value = folded;
                out.push_back(make(a, std::move(c)));
                break;
            }
            case IrStmtKind::Return: {
                IrStmtReturn c = cast<IrStmtReturn>(stmt);
                if (c.value) c.value = fp(c.value);
                out.push_back(make(a, std::move(c)));
                break;
            }
            case IrStmtKind::ExprStmt: {
                IrStmtExprStmt c = cast<IrStmtExprStmt>(stmt);
                c.expr = fp(c.expr);
                out.push_back(make(a, std::move(c)));
                break;
            }
            case IrStmtKind::If: {
                const IrStmtIf& s = cast<IrStmtIf>(stmt);
                IrExpr cond = fp(s.condition);
                IrStmtIf c = s;
                c.condition = cond;
                if (const IrExprBoolLiteral* b = as<IrExprBoolLiteral>(cond)) {
                    // Wrap the surviving branch in an `if true` (DCE cleans up): the
                    // else branch of a false condition now sits in the then branch,
                    // so the condition must say it runs.
                    std::vector<IrStmt> branch = b->value ? s.thenBranch : (s.elseBranch ? *s.elseBranch : std::vector<IrStmt>{});
                    OrderedMap<std::string, IrExpr> copy = constants;
                    c.condition = make(a, IrExprBoolLiteral{true});
                    c.thenBranch = propagateStmts(branch, copy);
                    c.elseBranch = std::nullopt;
                } else {
                    OrderedMap<std::string, IrExpr> thenCopy = constants;
                    c.thenBranch = propagateStmts(s.thenBranch, thenCopy);
                    if (s.elseBranch) {
                        OrderedMap<std::string, IrExpr> elseCopy = constants;
                        c.elseBranch = propagateStmts(*s.elseBranch, elseCopy);
                    }
                }
                // A variable assigned in a conditionally-executed branch is no longer known after the `if`.
                invalidate(constants, collectAssigned(s.thenBranch));
                if (s.elseBranch) invalidate(constants, collectAssigned(*s.elseBranch));
                out.push_back(make(a, std::move(c)));
                break;
            }
            case IrStmtKind::Scope: {
                IrStmtScope c = cast<IrStmtScope>(stmt);
                OrderedMap<std::string, IrExpr> copy = constants;
                c.body = propagateStmts(c.body, copy);
                // Reassignments to outer variables inside the scope persist.
                invalidate(constants, collectAssigned(cast<IrStmtScope>(stmt).body));
                out.push_back(make(a, std::move(c)));
                break;
            }
            case IrStmtKind::Assert: {
                IrStmtAssert c = cast<IrStmtAssert>(stmt);
                c.condition = fp(c.condition);
                c.message = fp(c.message);
                out.push_back(make(a, std::move(c)));
                break;
            }
            case IrStmtKind::Trace: {
                IrStmtTrace c = cast<IrStmtTrace>(stmt);
                c.level = fp(c.level);
                c.message = fp(c.message);
                out.push_back(make(a, std::move(c)));
                break;
            }
            case IrStmtKind::While: {
                const IrStmtWhile& s = cast<IrStmtWhile>(stmt);
                // Variables mutated in the loop body are not constant across iterations.
                OrderedSet<std::string> assigned = collectAssigned(s.body);
                OrderedMap<std::string, IrExpr> inner = constants;
                invalidate(inner, assigned);
                IrStmtWhile c = s;
                c.condition = foldExpr(propagateExpr(s.condition, inner));
                c.body = propagateStmts(s.body, inner);
                invalidate(constants, assigned);
                out.push_back(make(a, std::move(c)));
                break;
            }
            case IrStmtKind::For: {
                const IrStmtFor& s = cast<IrStmtFor>(stmt);
                // The counter and any body-assigned variables vary per iteration.
                OrderedSet<std::string> assigned = collectAssigned(s.body);
                assigned.add(s.counter);
                if (s.indexName) assigned.add(*s.indexName);
                IrExpr start = fp(s.start);
                IrExpr end = fp(s.end);
                OrderedMap<std::string, IrExpr> inner = constants;
                invalidate(inner, assigned);
                IrStmtFor c = s;
                c.start = start;
                c.end = end;
                if (s.step) c.step = fp(s.step);
                c.body = propagateStmts(s.body, inner);
                invalidate(constants, assigned);
                out.push_back(make(a, std::move(c)));
                break;
            }
            case IrStmtKind::Loop: {
                const IrStmtLoop& s = cast<IrStmtLoop>(stmt);
                OrderedSet<std::string> assigned = collectAssigned(s.body);
                OrderedMap<std::string, IrExpr> inner = constants;
                invalidate(inner, assigned);
                IrStmtLoop c = s;
                c.body = propagateStmts(s.body, inner);
                invalidate(constants, assigned);
                out.push_back(make(a, std::move(c)));
                break;
            }
            case IrStmtKind::Break:
            case IrStmtKind::Continue:
            case IrStmtKind::Exchange:
                out.push_back(stmt);
                break;
            case IrStmtKind::IndexAssign: {
                IrStmtIndexAssign c = cast<IrStmtIndexAssign>(stmt);
                c.target = fp(c.target);
                c.index = fp(c.index);
                c.value = fp(c.value);
                out.push_back(make(a, std::move(c)));
                break;
            }
            case IrStmtKind::MemberAssign: {
                IrStmtMemberAssign c = cast<IrStmtMemberAssign>(stmt);
                c.target = fp(c.target);
                c.value = fp(c.value);
                out.push_back(make(a, std::move(c)));
                break;
            }
            case IrStmtKind::Yield: {
                IrStmtYield c = cast<IrStmtYield>(stmt);
                c.value = fp(c.value);
                out.push_back(make(a, std::move(c)));
                break;
            }
            case IrStmtKind::When: {
                const IrStmtWhen& s = cast<IrStmtWhen>(stmt);
                IrStmtWhen c = s;
                c.scrutinee = fp(s.scrutinee);
                for (IrWhenBranch& b : c.branches) {
                    for (IrExpr& p : b.patterns) p = fp(p);
                    OrderedMap<std::string, IrExpr> copy = constants;
                    b.body = propagateStmts(b.body, copy);
                }
                if (s.elseBranch) {
                    OrderedMap<std::string, IrExpr> copy = constants;
                    c.elseBranch = propagateStmts(*s.elseBranch, copy);
                }
                for (const IrWhenBranch& b : s.branches) invalidate(constants, collectAssigned(b.body));
                if (s.elseBranch) invalidate(constants, collectAssigned(*s.elseBranch));
                out.push_back(make(a, std::move(c)));
                break;
            }
            case IrStmtKind::Throw: {
                IrStmtThrow c = cast<IrStmtThrow>(stmt);
                c.value = fp(c.value);
                out.push_back(make(a, std::move(c)));
                break;
            }
            case IrStmtKind::Try: {
                const IrStmtTry& s = cast<IrStmtTry>(stmt);
                IrStmtTry c = s;
                OrderedMap<std::string, IrExpr> bodyCopy = constants;
                c.body = propagateStmts(s.body, bodyCopy);
                if (s.catchBody) {
                    OrderedMap<std::string, IrExpr> catchCopy = constants;
                    c.catchBody = propagateStmts(*s.catchBody, catchCopy);
                }
                invalidate(constants, collectAssigned(s.body));
                if (s.catchBody) invalidate(constants, collectAssigned(*s.catchBody));
                out.push_back(make(a, std::move(c)));
                break;
            }
            case IrStmtKind::Defer: {
                const IrStmtDefer& s = cast<IrStmtDefer>(stmt);
                IrStmtDefer c = s;
                OrderedMap<std::string, IrExpr> copy = constants;
                c.body = propagateStmts(s.body, copy);
                invalidate(constants, collectAssigned(s.body));
                out.push_back(make(a, std::move(c)));
                break;
            }
            case IrStmtKind::Effect: {
                const IrStmtEffect& s = cast<IrStmtEffect>(stmt);
                IrStmtEffect c = s;
                OrderedMap<std::string, IrExpr> copy = constants;
                c.body = propagateStmts(s.body, copy);
                invalidate(constants, collectAssigned(s.body));
                out.push_back(make(a, std::move(c)));
                break;
            }
            case IrStmtKind::ForEach: {
                const IrStmtForEach& s = cast<IrStmtForEach>(stmt);
                OrderedSet<std::string> assigned = collectAssigned(s.body);
                assigned.add(s.elem);
                OrderedMap<std::string, IrExpr> inner = constants;
                invalidate(inner, assigned);
                IrStmtForEach c = s;
                c.iterable = fp(s.iterable);
                c.body = propagateStmts(s.body, inner);
                invalidate(constants, assigned);
                out.push_back(make(a, std::move(c)));
                break;
            }
        }
    }
    return out;
}

void IrOptimizer::invalidate(OrderedMap<std::string, IrExpr>& constants, const OrderedSet<std::string>& names) {
    for (const std::string& name : names) constants.remove(name);
}

OrderedSet<std::string> IrOptimizer::collectAssigned(const std::vector<IrStmt>& stmts) {
    OrderedSet<std::string> assigned;
    std::function<void(const IrStmt&)> visit = [&](const IrStmt& stmt) {
        auto all = [&](const std::vector<IrStmt>& body) {
            for (const IrStmt& s : body) visit(s);
        };
        switch (stmt.kind()) {
            case IrStmtKind::Assignment: assigned.add(cast<IrStmtAssignment>(stmt).name); break;
            case IrStmtKind::If: {
                const IrStmtIf& s = cast<IrStmtIf>(stmt);
                all(s.thenBranch);
                if (s.elseBranch) all(*s.elseBranch);
                break;
            }
            case IrStmtKind::Scope: all(cast<IrStmtScope>(stmt).body); break;
            case IrStmtKind::While: all(cast<IrStmtWhile>(stmt).body); break;
            case IrStmtKind::For: {
                const IrStmtFor& s = cast<IrStmtFor>(stmt);
                assigned.add(s.counter);
                if (s.indexName) assigned.add(*s.indexName);
                all(s.body);
                break;
            }
            case IrStmtKind::ForEach: {
                const IrStmtForEach& s = cast<IrStmtForEach>(stmt);
                assigned.add(s.elem);
                if (s.indexName) assigned.add(*s.indexName);
                all(s.body);
                break;
            }
            case IrStmtKind::Loop: all(cast<IrStmtLoop>(stmt).body); break;
            case IrStmtKind::When: {
                const IrStmtWhen& s = cast<IrStmtWhen>(stmt);
                for (const IrWhenBranch& b : s.branches) all(b.body);
                if (s.elseBranch) all(*s.elseBranch);
                break;
            }
            case IrStmtKind::Try: {
                const IrStmtTry& s = cast<IrStmtTry>(stmt);
                all(s.body);
                if (s.catchBody) all(*s.catchBody);
                break;
            }
            case IrStmtKind::Defer: all(cast<IrStmtDefer>(stmt).body); break;
            default:
                break;
        }
    };
    for (const IrStmt& s : stmts) visit(s);
    for (const IrStmt& s : stmts) assigned = plusAll(assigned, collectExchanged(s));
    for (const IrStmt& s : stmts) forEachIncrement(s, [&](const IrExprIncDec& inc) { assigned.add(inc.target->name); });
    // An argument for a borrowed parameter may be written by the callee.
    for (const IrStmt& s : stmts) assigned = plusAll(assigned, borrowedArguments(s));
    return assigned;
}

void IrOptimizer::forEachLambda(const IrStmt& stmt, const std::function<void(const IrExprLambda&)>& action) {
    auto saved = lambdaSink;
    lambdaSink = action;
    OrderedSet<std::string> scratch;
    collectReferencedNamesFromStmt(stmt, scratch);
    lambdaSink = saved;
}

/** Runs [action] with the name and the initializer of each `lazy` binding in [stmts]. */
void IrOptimizer::forEachLazy(const std::vector<IrStmt>& stmts, const std::function<void(const std::string&, const IrExpr&)>& action) {
    auto saved = lazySink;
    lazySink = action;
    OrderedSet<std::string> scratch;
    for (const IrStmt& stmt : stmts) collectReferencedNamesFromStmt(stmt, scratch);
    lazySink = saved;
}

OrderedSet<std::string> IrOptimizer::collectExchanged(const IrStmt& stmt) {
    OrderedSet<std::string> names;
    std::function<std::optional<std::string>(const IrExpr&)> root = [&](const IrExpr& place) -> std::optional<std::string> {
        if (const IrExprVar* v = as<IrExprVar>(place)) return v->name;
        if (const IrExprMember* m = as<IrExprMember>(place)) return root(m->target);
        if (const IrExprIndex* i = as<IrExprIndex>(place)) return root(i->target);
        return std::nullopt;
    };
    auto saved = exchangeSink;
    exchangeSink = [&](const IrStmtExchange& exchange) {
        if (std::optional<std::string> l = root(exchange.left)) names.add(*l);
        if (std::optional<std::string> r = root(exchange.right)) names.add(*r);
    };
    OrderedSet<std::string> scratch;
    collectReferencedNamesFromStmt(stmt, scratch);
    exchangeSink = saved;
    return names;
}

OrderedSet<std::string> IrOptimizer::borrowedArguments(const IrStmt& stmt) {
    OrderedSet<std::string> names;
    forEachCall(stmt, [&](const IrExprCall& call) {
        // A call through a function value writes what that value's type says it may.
        const IrTypeFunction* closure = call.receiver ? irAs<IrTypeFunction>(typeOf(call.receiver)) : nullptr;
        const OrderedSet<int32_t>* params = closure ? &closure->exclusive : borrowedParams.get(call.name);
        if (!params) return;
        for (int32_t index : *params) {
            IrExpr place = index >= 0 && (size_t)index < call.args.size() ? call.args[(size_t)index] : IrExpr{};
            while (is<IrExprMember>(place) || is<IrExprIndex>(place)) {
                place = is<IrExprMember>(place) ? cast<IrExprMember>(place).target : cast<IrExprIndex>(place).target;
            }
            if (const IrExprVar* v = as<IrExprVar>(place)) names.add(v->name);
        }
    });
    return names;
}

void IrOptimizer::forEachCall(const IrStmt& stmt, const std::function<void(const IrExprCall&)>& action) {
    auto saved = callSink;
    callSink = action;
    OrderedSet<std::string> scratch;
    collectReferencedNamesFromStmt(stmt, scratch);
    callSink = saved;
}

void IrOptimizer::forEachIncrement(const IrStmt& stmt, const std::function<void(const IrExprIncDec&)>& action) {
    auto saved = incrementSink;
    incrementSink = action;
    OrderedSet<std::string> scratch;
    collectReferencedNamesFromStmt(stmt, scratch);
    incrementSink = saved;
}

bool IrOptimizer::keepsItsType(const IrType& declared, const IrExpr& value) {
    return !irIs<IrTypeNullable>(declared) || irIs<IrTypeNullable>(typeOf(value));
}

IrExpr IrOptimizer::propagateExpr(const IrExpr& expr, const OrderedMap<std::string, IrExpr>& constants) {
    Arena& a = *arena;
    switch (expr.kind()) {
        case IrExprKind::Var: {
            const IrExpr* known = constants.get(cast<IrExprVar>(expr).name);
            return known ? *known : expr;
        }
        case IrExprKind::Binary: {
            IrExprBinary c = cast<IrExprBinary>(expr);
            c.left = propagateExpr(c.left, constants);
            c.right = propagateExpr(c.right, constants);
            return make(a, std::move(c));
        }
        case IrExprKind::Unary: {
            IrExprUnary c = cast<IrExprUnary>(expr);
            c.operand = propagateExpr(c.operand, constants);
            return make(a, std::move(c));
        }
        case IrExprKind::IncDec: return expr;  // a writable location must never become a literal
        case IrExprKind::EnumToString: {
            IrExprEnumToString c = cast<IrExprEnumToString>(expr);
            c.value = propagateExpr(c.value, constants);
            return make(a, std::move(c));
        }
        case IrExprKind::Call: {
            IrExprCall c = cast<IrExprCall>(expr);
            for (IrExpr& arg : c.args) arg = propagateExpr(arg, constants);
            if (c.receiver) c.receiver = propagateExpr(c.receiver, constants);
            return make(a, std::move(c));
        }
        case IrExprKind::IfExpr: {
            IrExprIfExpr c = cast<IrExprIfExpr>(expr);
            c.condition = propagateExpr(c.condition, constants);
            c.thenExpr = propagateExpr(c.thenExpr, constants);
            c.elseExpr = propagateExpr(c.elseExpr, constants);
            return make(a, std::move(c));
        }
        default:
            return expr;
    }
}

bool IrOptimizer::isConstant(const IrExpr& expr) {
    switch (expr.kind()) {
        case IrExprKind::UnitLiteral:
        case IrExprKind::IntLiteral:
        case IrExprKind::DoubleLiteral:
        case IrExprKind::StringLiteral:
        case IrExprKind::EnumLiteral:
        case IrExprKind::BoolLiteral:
        case IrExprKind::CharLiteral:
            return true;
        default:
            return false;
    }
}

// -- Pass 3: dead code elimination -------------------------------------------------------------

IrProgram IrOptimizer::deadCodeElimination(const IrProgram& program) {
    IrProgram out = program;
    for (IrTopLevel& item : out.items) {
        if (const IrTopLevelGlobal* g = as<IrTopLevelGlobal>(item)) {
            IrTopLevelGlobal c = *g;
            c.stmt = eliminateDeadCode({g->stmt}).front();
            item = make(*arena, std::move(c));
        } else if (const IrTopLevelFunc* f = as<IrTopLevelFunc>(item)) {
            IrFunction function = f->function;
            function.body = eliminateDeadCode(function.body);
            item = make(*arena, IrTopLevelFunc{std::move(function)});
        } else if (const IrTopLevelTest* t = as<IrTopLevelTest>(item)) {
            IrTopLevelTest c = *t;
            c.body = eliminateDeadCode(c.body);
            item = make(*arena, std::move(c));
        }
    }
    return out;
}

std::vector<IrStmt> IrOptimizer::eliminateDeadCode(const std::vector<IrStmt>& body) {
    std::vector<IrStmt> result;
    for (const IrStmt& stmt : body) {
        IrStmt cleaned = stmt;
        if (const IrStmtIf* s = as<IrStmtIf>(stmt)) {
            if (const IrExprBoolLiteral* cond = as<IrExprBoolLiteral>(s->condition)) {
                // Constant condition - inline the taken branch directly.
                std::vector<IrStmt> branch = cond->value ? s->thenBranch : (s->elseBranch ? *s->elseBranch : std::vector<IrStmt>{});
                std::vector<IrStmt> kept = eliminateDeadCode(branch);
                result.insert(result.end(), kept.begin(), kept.end());
                continue;
            }
            IrStmtIf c = *s;
            c.thenBranch = eliminateDeadCode(s->thenBranch);
            if (s->elseBranch) c.elseBranch = eliminateDeadCode(*s->elseBranch);
            cleaned = make(*arena, std::move(c));
        } else if (const IrStmtScope* sc = as<IrStmtScope>(stmt)) {
            IrStmtScope c = *sc;
            c.body = eliminateDeadCode(sc->body);
            cleaned = make(*arena, std::move(c));
        }
        result.push_back(cleaned);
        if (is<IrStmtReturn>(stmt)) break;
    }
    return result;
}

// -- Pass 4: unused symbol elimination ---------------------------------------------------------

// reach() follows a witness arm only if its descriptor can occur. Every pass
// that removes callees using that result must also remove the unvisited arms,
// even when the dispatcher itself is kept as part of the program's own code.
static bool pruneDescriptorBranches(IrFunction& function, const IrOptimizer::Reach& reached) {
    return std::erase_if(function.body, [&](const IrStmt& s) {
        auto descriptor = IrOptimizer::describedBranch(s);
        return descriptor && !reached.names.contains(IrOptimizer::describedName(*descriptor));
    }) != 0;
}

IrProgram IrOptimizer::shakeLibrary(const IrProgram& program) {
    std::vector<std::string> own;
    for (const IrTopLevel& item : program.items) {
        if (const IrTopLevelFunc* f = as<IrTopLevelFunc>(item)) {
            if (!f->function.isLibrary && !f->function.isCopied) own.push_back(f->function.name);
        } else if (const IrTopLevelGlobal* g = as<IrTopLevelGlobal>(item)) {
            if (std::optional<std::string> n = declaredName(g->stmt)) own.push_back(*n);
        }
    }
    for (const std::string& r : exportRoots) own.push_back(r);
    Reach reached = reach(program, own);
    std::vector<IrTopLevel> items;
    for (const IrTopLevel& item : program.items) {
        if (const auto* f = as<IrTopLevelFunc>(item)) {
            if (!reached.functions.contains(f->function.name)) continue;
            if (isDescriptorDispatch(f->function)) {
                IrTopLevelFunc copy = *f;
                if (pruneDescriptorBranches(copy.function, reached)) {
                    items.push_back(make(*arena, std::move(copy)));
                    continue;
                }
            }
        }
        items.push_back(item);
    }
    IrProgram out = program;
    out.items = std::move(items);
    return out;
}

void IrOptimizer::noteMember(const IrType& receiver, const std::string& member) {
    if (!implicitSink) return;
    implicitSink->members.add(member);
    if (std::optional<std::string> owner = ownerName(receiver)) implicitSink->types.add(*owner);
}

void IrOptimizer::noteOperator(const IrExprBinary& expr) {
    if (!implicitSink) return;
    IrType leftType = typeOf(expr.left);
    if (!canHoldPack(leftType)) return;
    if (std::optional<std::string> symbol = binaryOperatorSymbol(expr.op)) implicitSink->operators.add(*symbol);
    if (std::optional<std::string> owner = ownerName(leftType)) implicitSink->types.add(*owner);
}

bool IrOptimizer::canHoldPack(const IrType& type) {
    if (irIs<IrTypeNamed>(type) || irIs<IrTypeAny>(type)) return true;
    if (const IrTypeNullable* n = irAs<IrTypeNullable>(type)) return canHoldPack(n->inner);
    return false;
}

std::optional<std::string> IrOptimizer::ownerName(const IrType& type) {
    switch (type.kind()) {
        case IrTypeKind::Named: return irCast<IrTypeNamed>(type).name;
        case IrTypeKind::Nullable: return ownerName(irCast<IrTypeNullable>(type).inner);
        case IrTypeKind::Pointer: return ownerName(irCast<IrTypePointer>(type).inner);
        case IrTypeKind::Any:
        case IrTypeKind::Unit:
        case IrTypeKind::Nothing:
        case IrTypeKind::Function:
        case IrTypeKind::Array:
        case IrTypeKind::Tuple:
        case IrTypeKind::Task:
        case IrTypeKind::Map:
        case IrTypeKind::Set:
        case IrTypeKind::Variant:
            return std::nullopt;
        default:
            return toString(type);
    }
}

OrderedSet<std::string> IrOptimizer::implicitTargetsAmong(const ImplicitUses& uses, const std::vector<std::string>& candidates,
                                                          const OrderedSet<std::string>& visited) {
    if (uses.types.empty()) return {};
    OrderedSet<std::string> operators;
    for (const std::string& symbol : uses.operators) {
        operators.add(mangleMethodSymbol(symbol));
        for (const std::string& operand : uses.types) operators.add(mangleMethodSymbol(symbol + "@" + operand));
    }
    OrderedSet<std::string> found;
    for (const std::string& name : candidates) {
        if (visited.contains(name)) continue;
        size_t at = name.find('_');
        while (at != std::string::npos) {
            if (uses.types.contains(name.substr(0, at))) {
                std::string rest = name.substr(at + 1);
                if (uses.members.contains(rest) || operators.contains(rest) || (startsWith(rest, "prop_") && uses.members.contains(rest.substr(5)))) {
                    found.add(name);
                    break;
                }
            }
            at = name.find('_', at + 1);
        }
    }
    return found;
}

std::optional<std::string> IrOptimizer::declaredName(const IrStmt& stmt) {
    if (const IrStmtVarDecl* v = as<IrStmtVarDecl>(stmt)) return v->name;
    if (const IrStmtFinDecl* f = as<IrStmtFinDecl>(stmt)) return f->name;
    if (const IrStmtLetDecl* l = as<IrStmtLetDecl>(stmt)) return l->name;
    return std::nullopt;
}

std::string IrOptimizer::describedName(int64_t descriptor) { return "__described_" + str((long long)descriptor); }

/** The drop descriptor [stmt], a branch of a `__witness_*` dispatcher, answers for (`if __descriptor == 3 { … }`). */
std::optional<int64_t> IrOptimizer::describedBranch(const IrStmt& stmt) {
    const IrStmtIf* branch = as<IrStmtIf>(stmt);
    const IrExprBinary* test = branch && !branch->elseBranch ? as<IrExprBinary>(branch->condition) : nullptr;
    const IrExprIntLiteral* described = test && test->op == IrBinaryOp::EQ ? as<IrExprIntLiteral>(test->right) : nullptr;
    return described && described->descriptor ? std::optional<int64_t>(described->value) : std::nullopt;
}

bool IrOptimizer::isDescriptorDispatch(const IrFunction& func) {
    return startsWith(func.name, "__witness_") &&
           std::any_of(func.body.begin(), func.body.end(), [](const IrStmt& s) { return describedBranch(s).has_value(); });
}

IrOptimizer::Reach IrOptimizer::reach(const IrProgram& program, const std::vector<std::string>& roots) {
    OrderedSet<std::string> usedNames;
    OrderedMap<std::string, const IrFunction*> funcMap;
    OrderedMap<std::string, IrExpr> globalInitializers;
    for (const IrTopLevel& item : program.items) {
        if (const IrTopLevelFunc* f = as<IrTopLevelFunc>(item)) {
            funcMap.set(f->function.name, &f->function);
        } else if (const IrTopLevelGlobal* g = as<IrTopLevelGlobal>(item)) {
            std::optional<std::string> name = declaredName(g->stmt);
            if (!name) continue;
            if (const IrStmtVarDecl* v = as<IrStmtVarDecl>(g->stmt)) globalInitializers.set(*name, v->initializer);
            else if (const IrStmtFinDecl* fd = as<IrStmtFinDecl>(g->stmt)) globalInitializers.set(*name, fd->initializer);
            else if (const IrStmtLetDecl* l = as<IrStmtLetDecl>(g->stmt)) globalInitializers.set(*name, l->initializer);
        }
    }

    // Functions and global initializers form one dependency graph.
    std::deque<std::string> worklist;
    auto enqueue = [&](const OrderedSet<std::string>& refs) {
        for (const std::string& r : refs) usedNames.add(r);
        for (const std::string& ref : refs) {
            if (funcMap.contains(ref) || globalInitializers.contains(ref)) worklist.push_back(ref);
        }
        // A real number written as text keeps the functions the compiled targets write it with.
        if (refs.contains(Intrinsics::REALS)) {
            for (const char* text : {Intrinsics::DOUBLE_TEXT, Intrinsics::FLOAT_TEXT}) {
                if (!funcMap.contains(text)) continue;
                usedNames.add(text);
                worklist.push_back(text);
            }
        }
        // `inject Type` reaches its singleton factory indirectly.
        if (refs.contains("__inject")) {
            for (const auto& [singleton, f] : funcMap) {
                if (startsWith(singleton, "__singleton_")) {
                    usedNames.add(singleton);
                    worklist.push_back(singleton);
                }
            }
        }
    };

    ImplicitUses uses;
    ImplicitUses* savedSink = implicitSink;
    implicitSink = &uses;
    reachedFrom = &funcMap;
    struct Restore {
        IrOptimizer& self;
        ImplicitUses* saved;
        ~Restore() {
            self.implicitSink = saved;
            self.reachedFrom = nullptr;
        }
    } restore{*this, savedSink};
    if (funcMap.contains("main")) worklist.push_back("main");
    OrderedSet<std::string> rootSet;
    for (const std::string& r : roots) rootSet.add(r);
    enqueue(rootSet);
    // Spec `impl` methods are reached only through dynamic dispatch.
    for (const IrSpecTable& table : program.specTables) {
        for (const IrSpecImpl& impl : table.impls) {
            for (const auto& [m, fn] : impl.methodFuncs) {
                if (funcMap.contains(fn)) {
                    usedNames.add(fn);
                    worklist.push_back(fn);
                }
            }
        }
    }
    // Tests and exported bridge globals are always kept.
    for (const IrTopLevel& item : program.items) {
        if (const IrTopLevelTest* t = as<IrTopLevelTest>(item)) {
            enqueue(collectReferencedNames(t->body));
        } else if (const IrTopLevelGlobal* g = as<IrTopLevelGlobal>(item); g && g->exportName) {
            enqueue(collectReferencedNames({g->stmt}));
        }
    }
    OrderedSet<std::string> reachableFuncs;
    OrderedSet<std::string> visited;
    // A dispatcher's branches not reached yet: each waits for a value of its type to be described somewhere reached.
    std::vector<IrStmt> undescribed;
    do {
        while (!worklist.empty()) {
            std::string name = worklist.front();
            worklist.pop_front();
            if (!visited.add(name)) continue;
            const IrFunction* const* func = funcMap.get(name);
            if (func) {
                reachableFuncs.add(name);
                const Demand* demand = (*func)->isPrecompiled ? precompiledDemands.get(name) : nullptr;
                if (demand) {
                    for (const std::string& m : demand->members) uses.members.add(m);
                    for (const std::string& o : demand->operators) uses.operators.add(o);
                    for (const std::string& t : demand->types) uses.types.add(t);
                    enqueue(demand->names);
                } else if (isDescriptorDispatch(**func)) {
                    std::vector<IrStmt> always;
                    for (const IrStmt& s : (*func)->body) (describedBranch(s) ? undescribed : always).push_back(s);
                    enqueue(collectReferencedNames(always));
                } else {
                    enqueue(collectReferencedNames((*func)->body));
                }
            } else {
                const IrExpr* init = globalInitializers.get(name);
                enqueue(collectReferencedNamesFromExpr(init ? *init : IrExpr{}));
            }
        }
        for (bool grew = true; grew;) {
            std::vector<IrStmt> waiting;
            for (const IrStmt& branch : undescribed) {
                if (usedNames.contains(describedName(*describedBranch(branch)))) enqueue(collectReferencedNames(cast<IrStmtIf>(branch).thenBranch));
                else waiting.push_back(branch);
            }
            grew = waiting.size() != undescribed.size();
            undescribed = std::move(waiting);
        }
        // Each function reached can ask for more members, so pairing runs until neither grows.
        std::vector<std::string> candidates;
        for (const auto& [n, f] : funcMap) candidates.push_back(n);
        enqueue(implicitTargetsAmong(uses, candidates, visited));
    } while (!worklist.empty());
    return Reach{reachableFuncs, usedNames};
}

IrProgram IrOptimizer::unusedSymbolElimination(const IrProgram& program) {
    std::vector<std::string> roots(exportRoots.begin(), exportRoots.end());
    Reach reached = reach(program, roots);
    std::vector<IrTopLevel> items;
    for (const IrTopLevel& item : program.items) {
        bool keep = true;
        if (const IrTopLevelFunc* f = as<IrTopLevelFunc>(item)) {
            keep = reached.functions.contains(f->function.name);
        } else if (const IrTopLevelGlobal* g = as<IrTopLevelGlobal>(item)) {
            if (!g->exportName) {
                std::optional<std::string> name = declaredName(g->stmt);
                keep = name && reached.names.contains(*name);
            }
        }
        if (!keep) continue;
        if (const IrTopLevelFunc* f = as<IrTopLevelFunc>(item)) {
            IrFunction function = f->function;
            if (isDescriptorDispatch(function)) pruneDescriptorBranches(function, reached);
            items.push_back(make(*arena, IrTopLevelFunc{removeUnusedLocals(function)}));
        } else {
            items.push_back(item);
        }
    }
    IrProgram out = program;
    out.items = std::move(items);
    return out;
}

IrFunction IrOptimizer::removeUnusedLocals(const IrFunction& func) {
    OrderedSet<std::string> usedVars = collectReferencedVarNames(func.body);
    IrFunction out = func;
    out.body = removeUnusedDeclsFromBody(func.body, usedVars);
    return out;
}

bool IrOptimizer::hasSideEffects(const IrExpr& expr) {
    switch (expr.kind()) {
        case IrExprKind::Call:
        case IrExprKind::MethodCall:
        case IrExprKind::StructCtor:
        case IrExprKind::Await:
        case IrExprKind::IncDec:
        case IrExprKind::CatchExpr:
            return true;
        case IrExprKind::Binary: return hasSideEffects(cast<IrExprBinary>(expr).left) || hasSideEffects(cast<IrExprBinary>(expr).right);
        case IrExprKind::Unary: return hasSideEffects(cast<IrExprUnary>(expr).operand);
        case IrExprKind::NumCast: return hasSideEffects(cast<IrExprNumCast>(expr).value);
        case IrExprKind::Index: return hasSideEffects(cast<IrExprIndex>(expr).target) || hasSideEffects(cast<IrExprIndex>(expr).index);
        case IrExprKind::Member: return hasSideEffects(cast<IrExprMember>(expr).target);
        case IrExprKind::TupleAccess: return hasSideEffects(cast<IrExprTupleAccess>(expr).target);
        case IrExprKind::ArrayLiteral:
            for (const IrExpr& e : cast<IrExprArrayLiteral>(expr).elements) {
                if (hasSideEffects(e)) return true;
            }
            return false;
        case IrExprKind::SetLit:
            for (const IrExpr& e : cast<IrExprSetLit>(expr).elements) {
                if (hasSideEffects(e)) return true;
            }
            return false;
        case IrExprKind::MapLit:
            for (const auto& [k, v] : cast<IrExprMapLit>(expr).entries) {
                if (hasSideEffects(k) || hasSideEffects(v)) return true;
            }
            return false;
        case IrExprKind::TupleLit:
            for (const IrExpr& e : cast<IrExprTupleLit>(expr).elements) {
                if (hasSideEffects(e)) return true;
            }
            return false;
        case IrExprKind::VariantLit:
            for (const IrExpr& e : cast<IrExprVariantLit>(expr).elements) {
                if (hasSideEffects(e)) return true;
            }
            return false;
        case IrExprKind::StringTemplate:
            for (const IrTemplatePart& p : cast<IrExprStringTemplate>(expr).parts) {
                if (!p.isLiteral && hasSideEffects(p.expr)) return true;
            }
            return false;
        case IrExprKind::IfExpr: {
            const IrExprIfExpr& e = cast<IrExprIfExpr>(expr);
            return hasSideEffects(e.condition) || hasSideEffects(e.thenExpr) || hasSideEffects(e.elseExpr);
        }
        case IrExprKind::Spread: return hasSideEffects(cast<IrExprSpread>(expr).array);
        default:
            return false;
    }
}

std::vector<IrStmt> IrOptimizer::removeUnusedDeclsFromBody(const std::vector<IrStmt>& body, const OrderedSet<std::string>& usedVars) {
    std::vector<IrStmt> out;
    for (const IrStmt& stmt : body) {
        // An unused declaration is dropped, but its initializer may have side effects. A lazy one never runs.
        auto declaration = [&](const std::string& name, const IrExpr& initializer, bool lazy) {
            if (usedVars.contains(name)) out.push_back(stmt);
            else if (!lazy && hasSideEffects(initializer)) out.push_back(make(*arena, IrStmtExprStmt{initializer}));
        };
        if (const IrStmtVarDecl* v = as<IrStmtVarDecl>(stmt)) {
            declaration(v->name, v->initializer, v->lazy);
        } else if (const IrStmtFinDecl* f = as<IrStmtFinDecl>(stmt)) {
            declaration(f->name, f->initializer, f->lazy);
        } else if (const IrStmtLetDecl* l = as<IrStmtLetDecl>(stmt)) {
            declaration(l->name, l->initializer, l->lazy);
        } else if (const IrStmtIf* i = as<IrStmtIf>(stmt)) {
            IrStmtIf c = *i;
            c.thenBranch = removeUnusedDeclsFromBody(i->thenBranch, usedVars);
            if (i->elseBranch) c.elseBranch = removeUnusedDeclsFromBody(*i->elseBranch, usedVars);
            out.push_back(make(*arena, std::move(c)));
        } else if (const IrStmtScope* s = as<IrStmtScope>(stmt)) {
            std::vector<IrStmt> cleaned = removeUnusedDeclsFromBody(s->body, usedVars);
            if (!cleaned.empty()) {
                IrStmtScope c = *s;
                c.body = std::move(cleaned);
                out.push_back(make(*arena, std::move(c)));
            }
        } else {
            out.push_back(stmt);
        }
    }
    return out;
}

OrderedSet<std::string> IrOptimizer::referencedNames(const std::vector<IrStmt>& body) { return collectReferencedNames(body); }

OrderedSet<std::string> IrOptimizer::collectReferencedNames(const std::vector<IrStmt>& body) {
    OrderedSet<std::string> names;
    for (const IrStmt& stmt : body) collectReferencedNamesFromStmt(stmt, names);
    return names;
}

void IrOptimizer::collectReferencedNamesFromStmt(const IrStmt& stmt, OrderedSet<std::string>& names) {
    if (statementSink) statementSink(stmt);
    auto all = [&](const std::vector<IrStmt>& body) {
        for (const IrStmt& s : body) collectReferencedNamesFromStmt(s, names);
    };
    auto ex = [&](const IrExpr& e) { collectReferencedNamesFromExpr(e, names); };
    auto declared = [&](const auto& s) {
        if (lazySink && s.lazy) lazySink(s.name, s.initializer);
        ex(s.initializer);
    };
    switch (stmt.kind()) {
        case IrStmtKind::None: break;
        case IrStmtKind::VarDecl: declared(cast<IrStmtVarDecl>(stmt)); break;
        case IrStmtKind::FinDecl: declared(cast<IrStmtFinDecl>(stmt)); break;
        case IrStmtKind::LetDecl: declared(cast<IrStmtLetDecl>(stmt)); break;
        case IrStmtKind::Assignment:
            if (!namesLocal(cast<IrStmtAssignment>(stmt).name)) names.add(cast<IrStmtAssignment>(stmt).name);
            ex(cast<IrStmtAssignment>(stmt).value);
            break;
        case IrStmtKind::Return: ex(cast<IrStmtReturn>(stmt).value); break;
        case IrStmtKind::ExprStmt: ex(cast<IrStmtExprStmt>(stmt).expr); break;
        case IrStmtKind::If: {
            const IrStmtIf& s = cast<IrStmtIf>(stmt);
            ex(s.condition);
            all(s.thenBranch);
            if (s.elseBranch) all(*s.elseBranch);
            break;
        }
        case IrStmtKind::Scope: all(cast<IrStmtScope>(stmt).body); break;
        case IrStmtKind::Assert:
            ex(cast<IrStmtAssert>(stmt).condition);
            ex(cast<IrStmtAssert>(stmt).message);
            break;
        case IrStmtKind::Trace:
            ex(cast<IrStmtTrace>(stmt).level);
            ex(cast<IrStmtTrace>(stmt).message);
            break;
        case IrStmtKind::While:
            ex(cast<IrStmtWhile>(stmt).condition);
            all(cast<IrStmtWhile>(stmt).body);
            break;
        case IrStmtKind::For: {
            const IrStmtFor& s = cast<IrStmtFor>(stmt);
            ex(s.start);
            ex(s.end);
            ex(s.step);
            all(s.body);
            break;
        }
        case IrStmtKind::ForEach:
            ex(cast<IrStmtForEach>(stmt).iterable);
            all(cast<IrStmtForEach>(stmt).body);
            break;
        case IrStmtKind::Loop: all(cast<IrStmtLoop>(stmt).body); break;
        case IrStmtKind::Break:
        case IrStmtKind::Continue:
            break;
        case IrStmtKind::Exchange: {
            const IrStmtExchange& s = cast<IrStmtExchange>(stmt);
            if (exchangeSink) exchangeSink(s);
            ex(s.left);
            ex(s.right);
            break;
        }
        case IrStmtKind::IndexAssign: {
            const IrStmtIndexAssign& s = cast<IrStmtIndexAssign>(stmt);
            noteMember(typeOf(s.target), "oper[]=");
            ex(s.target);
            ex(s.index);
            ex(s.value);
            break;
        }
        case IrStmtKind::MemberAssign:
            ex(cast<IrStmtMemberAssign>(stmt).target);
            ex(cast<IrStmtMemberAssign>(stmt).value);
            break;
        case IrStmtKind::When: {
            const IrStmtWhen& s = cast<IrStmtWhen>(stmt);
            ex(s.scrutinee);
            for (const IrWhenBranch& b : s.branches) {
                for (const IrExpr& p : b.patterns) ex(p);
                all(b.body);
            }
            if (s.elseBranch) all(*s.elseBranch);
            break;
        }
        case IrStmtKind::Throw: ex(cast<IrStmtThrow>(stmt).value); break;
        case IrStmtKind::Yield: ex(cast<IrStmtYield>(stmt).value); break;
        case IrStmtKind::Try: {
            const IrStmtTry& s = cast<IrStmtTry>(stmt);
            all(s.body);
            if (s.catchBody) all(*s.catchBody);
            break;
        }
        case IrStmtKind::Defer: all(cast<IrStmtDefer>(stmt).body); break;
        case IrStmtKind::Effect: all(cast<IrStmtEffect>(stmt).body); break;
    }
}

void IrOptimizer::collectReferencedNamesFromExpr(const IrExpr& expr, OrderedSet<std::string>& names) {
    auto ex = [&](const IrExpr& e) { collectReferencedNamesFromExpr(e, names); };
    auto all = [&](const std::vector<IrExpr>& items) {
        for (const IrExpr& e : items) ex(e);
    };
    if (expr.kind() == IrExprKind::None) return;
    if (!names.contains(Intrinsics::REALS) && writesRealText(expr)) names.add(Intrinsics::REALS);
    switch (expr.kind()) {
        case IrExprKind::None: return;
        case IrExprKind::Var: {
            const IrExprVar& e = cast<IrExprVar>(expr);
            if (declaredNames && !declaredNames->contains(e.name)) break;
            if (irIs<IrTypeFunction>(e.type) || irIs<IrTypeAny>(e.type) || !namesLocal(e.name)) names.add(e.name);
            break;
        }
        case IrExprKind::Call: {
            const IrExprCall& e = cast<IrExprCall>(expr);
            names.add(e.name);
            if (callSink) callSink(e);
            // `purge` runs the value's destructor, found by its type's name.
            if (e.name == "__purge" || e.name == "__replace") {
                for (const IrExpr& a : e.args) noteMember(typeOf(a), "dtor");
            }
            ex(e.receiver);
            all(e.args);
            break;
        }
        case IrExprKind::Binary: {
            const IrExprBinary& e = cast<IrExprBinary>(expr);
            noteOperator(e);
            ex(e.left);
            ex(e.right);
            break;
        }
        case IrExprKind::Unary: ex(cast<IrExprUnary>(expr).operand); break;
        case IrExprKind::IncDec: {
            const IrExprIncDec& e = cast<IrExprIncDec>(expr);
            if (incrementSink) incrementSink(e);
            ex(IrExpr(e.target));
            break;
        }
        case IrExprKind::ArrayLiteral: all(cast<IrExprArrayLiteral>(expr).elements); break;
        case IrExprKind::SetLit: all(cast<IrExprSetLit>(expr).elements); break;
        case IrExprKind::Index: {
            const IrExprIndex& e = cast<IrExprIndex>(expr);
            noteMember(typeOf(e.target), "oper[]");
            ex(e.target);
            ex(e.index);
            break;
        }
        case IrExprKind::Member: {
            const IrExprMember& e = cast<IrExprMember>(expr);
            noteMember(typeOf(e.target), e.name);
            ex(e.target);
            break;
        }
        case IrExprKind::MethodCall: {
            const IrExprMethodCall& e = cast<IrExprMethodCall>(expr);
            noteMember(typeOf(e.target), e.name);
            ex(e.target);
            all(e.args);
            break;
        }
        case IrExprKind::StructCtor: {
            const IrExprStructCtor& e = cast<IrExprStructCtor>(expr);
            if (implicitSink) implicitSink->types.add(e.name);
            // Whatever has the pack last destroys it, without naming its destructor.
            noteMember(e.type, "dtor");
            all(e.args);
            break;
        }
        case IrExprKind::StringTemplate:
            for (const IrTemplatePart& p : cast<IrExprStringTemplate>(expr).parts) {
                if (!p.isLiteral) ex(p.expr);
            }
            break;
        case IrExprKind::MapLit:
            for (const auto& [k, v] : cast<IrExprMapLit>(expr).entries) {
                ex(k);
                ex(v);
            }
            break;
        case IrExprKind::TupleLit: all(cast<IrExprTupleLit>(expr).elements); break;
        case IrExprKind::VariantLit: all(cast<IrExprVariantLit>(expr).elements); break;
        case IrExprKind::TupleAccess: ex(cast<IrExprTupleAccess>(expr).target); break;
        case IrExprKind::CatchExpr:
            ex(cast<IrExprCatchExpr>(expr).expr);
            ex(cast<IrExprCatchExpr>(expr).fallback);
            break;
        case IrExprKind::IfExpr: {
            const IrExprIfExpr& e = cast<IrExprIfExpr>(expr);
            ex(e.condition);
            ex(e.thenExpr);
            ex(e.elseExpr);
            break;
        }
        case IrExprKind::NumCast: ex(cast<IrExprNumCast>(expr).value); break;
        case IrExprKind::Await: ex(cast<IrExprAwait>(expr).value); break;
        case IrExprKind::Spread: ex(cast<IrExprSpread>(expr).array); break;
        case IrExprKind::Lambda: {
            const IrExprLambda& e = cast<IrExprLambda>(expr);
            if (lambdaSink) lambdaSink(e);
            // What a captured value is made by, a copy's function, is called where the closure is built.
            for (const auto& [_, initializer] : e.captureInitializers) ex(initializer);
            for (const IrStmt& s : e.body) collectReferencedNamesFromStmt(s, names);
            break;
        }
        // An enum interpolated into a template is rendered through this.
        case IrExprKind::EnumToString: ex(cast<IrExprEnumToString>(expr).value); break;
        case IrExprKind::IntLiteral:
            if (cast<IrExprIntLiteral>(expr).descriptor) names.add(describedName(cast<IrExprIntLiteral>(expr).value));
            break;
        case IrExprKind::UnitLiteral:
        case IrExprKind::DoubleLiteral:
        case IrExprKind::StringLiteral:
        case IrExprKind::EnumLiteral:
        case IrExprKind::BoolLiteral:
        case IrExprKind::CharLiteral:
        case IrExprKind::SlotPattern:
            break;
    }
}

OrderedSet<std::string> IrOptimizer::collectReferencedNamesFromExpr(const IrExpr& expr) {
    OrderedSet<std::string> names;
    collectReferencedNamesFromExpr(expr, names);
    return names;
}

OrderedSet<std::string> IrOptimizer::collectReferencedVarNames(const std::vector<IrStmt>& body) {
    OrderedSet<std::string> names;
    for (const IrStmt& stmt : body) collectReferencedVarNamesFromStmt(stmt, names);
    return names;
}

void IrOptimizer::collectReferencedVarNamesFromStmt(const IrStmt& stmt, OrderedSet<std::string>& names) {
    auto all = [&](const std::vector<IrStmt>& body) {
        for (const IrStmt& s : body) collectReferencedVarNamesFromStmt(s, names);
    };
    auto ex = [&](const IrExpr& e) { collectReferencedNamesFromExpr(e, names); };
    switch (stmt.kind()) {
        case IrStmtKind::None: break;
        case IrStmtKind::VarDecl: ex(cast<IrStmtVarDecl>(stmt).initializer); break;
        case IrStmtKind::FinDecl: ex(cast<IrStmtFinDecl>(stmt).initializer); break;
        case IrStmtKind::LetDecl: ex(cast<IrStmtLetDecl>(stmt).initializer); break;
        case IrStmtKind::Assignment:
            names.add(cast<IrStmtAssignment>(stmt).name);
            ex(cast<IrStmtAssignment>(stmt).value);
            break;
        case IrStmtKind::Return: ex(cast<IrStmtReturn>(stmt).value); break;
        case IrStmtKind::ExprStmt: ex(cast<IrStmtExprStmt>(stmt).expr); break;
        case IrStmtKind::If: {
            const IrStmtIf& s = cast<IrStmtIf>(stmt);
            ex(s.condition);
            all(s.thenBranch);
            if (s.elseBranch) all(*s.elseBranch);
            break;
        }
        case IrStmtKind::Scope: all(cast<IrStmtScope>(stmt).body); break;
        case IrStmtKind::Assert:
            ex(cast<IrStmtAssert>(stmt).condition);
            ex(cast<IrStmtAssert>(stmt).message);
            break;
        case IrStmtKind::Trace:
            ex(cast<IrStmtTrace>(stmt).level);
            ex(cast<IrStmtTrace>(stmt).message);
            break;
        case IrStmtKind::While:
            ex(cast<IrStmtWhile>(stmt).condition);
            all(cast<IrStmtWhile>(stmt).body);
            break;
        case IrStmtKind::For: {
            const IrStmtFor& s = cast<IrStmtFor>(stmt);
            ex(s.start);
            ex(s.end);
            ex(s.step);
            all(s.body);
            break;
        }
        case IrStmtKind::ForEach:
            ex(cast<IrStmtForEach>(stmt).iterable);
            all(cast<IrStmtForEach>(stmt).body);
            break;
        case IrStmtKind::Loop: all(cast<IrStmtLoop>(stmt).body); break;
        case IrStmtKind::Break:
        case IrStmtKind::Continue:
            break;
        case IrStmtKind::Exchange: {
            const IrStmtExchange& s = cast<IrStmtExchange>(stmt);
            if (exchangeSink) exchangeSink(s);
            ex(s.left);
            ex(s.right);
            break;
        }
        case IrStmtKind::IndexAssign: {
            const IrStmtIndexAssign& s = cast<IrStmtIndexAssign>(stmt);
            ex(s.target);
            ex(s.index);
            ex(s.value);
            break;
        }
        case IrStmtKind::MemberAssign:
            ex(cast<IrStmtMemberAssign>(stmt).target);
            ex(cast<IrStmtMemberAssign>(stmt).value);
            break;
        case IrStmtKind::When: {
            const IrStmtWhen& s = cast<IrStmtWhen>(stmt);
            ex(s.scrutinee);
            for (const IrWhenBranch& b : s.branches) {
                for (const IrExpr& p : b.patterns) ex(p);
                all(b.body);
            }
            if (s.elseBranch) all(*s.elseBranch);
            break;
        }
        case IrStmtKind::Throw: ex(cast<IrStmtThrow>(stmt).value); break;
        case IrStmtKind::Yield: ex(cast<IrStmtYield>(stmt).value); break;
        case IrStmtKind::Try: {
            const IrStmtTry& s = cast<IrStmtTry>(stmt);
            all(s.body);
            if (s.catchBody) all(*s.catchBody);
            break;
        }
        case IrStmtKind::Defer: all(cast<IrStmtDefer>(stmt).body); break;
        case IrStmtKind::Effect: all(cast<IrStmtEffect>(stmt).body); break;
    }
}

}  // namespace azora
