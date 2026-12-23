// CtfeEvaluator: which calls of an `inline func` its body may be put in the place of.
//
// A call evaluates its arguments first, in order, each of them once, and its `return` leaves the function called. A body put in
// place of the call evaluates an argument wherever, and as often as, it names the parameter. So it goes there only where that is
// the same: `world.insert(world.spawn(), Gravity())` names each parameter once, in order, while `double(next())` for `x + x`
// would ask for two numbers. A call left standing is of the function itself, or, where it has type parameters, of a copy of it
// for the types of the call, which knows them as the body in place would.
#include "semantic/ctfe_evaluator.h"

#include "base/collections.h"
#include "base/text.h"
#include "frontend/ast_rewriter.h"
#include "frontend/local_names.h"
#include "semantic/inline_expansion.h"
#include "semantic/typed_copy.h"
#include "semantic/variadic_monomorphizer.h"

#include <algorithm>

namespace azora {

namespace {

/** Whether evaluating an expression does something, beside answering: calls, counts, moves, allocates. */
struct Deeds {
    CtfeEvaluator& evaluator;
    const Program& program;

    bool isType(const Expr& e) const {
        const ExprIdentifier* id = as<ExprIdentifier>(e);
        return id && (evaluator.table.lookupSlot(id->name) || evaluator.table.lookupEnum(id->name));
    }

    /** Whether [e] itself does something, its parts aside. */
    bool acts(const Expr& e) const {
        switch (e.kind()) {
            case ExprKind::Call: {
                const ExprCall& call = cast<ExprCall>(e);
                // Making a pack does no more than its arguments do; a constructor it wrote is a function.
                if (evaluator.table.lookupStruct(call.callee) && !evaluator.functionNamed(program, call.callee)) return false;
                bool constant = !call.args.empty() && std::all_of(call.args.begin(), call.args.end(), [&](const Expr& a) { return evaluator.isConstant(a); });
                return !constant || !evaluator.isConstant(evaluator.foldExpr(e, program).first);
            }
            case ExprKind::MethodCall: return !isType(cast<ExprMethodCall>(e).target);
            case ExprKind::InferredMember: return static_cast<bool>(cast<ExprInferredMember>(e).scopeCall);
            case ExprKind::Isolated: return cast<ExprIsolated>(e).op == OwnershipOp::TAKE;
            case ExprKind::IncDec:
            case ExprKind::Alloc:
            case ExprKind::Await:
            case ExprKind::TryPropagate:
            case ExprKind::CatchExpr:
            case ExprKind::MetaInvoke:
            case ExprKind::Inject:
                return true;
            default: return false;
        }
    }

    bool any(const Expr& e) const {
        bool found = false;
        AstRewriter walk(evaluator.arena);
        walk.onExpr = [&](AstRewriter& w, const Expr& inner) {
            // What a lambda does it does when it is called.
            if (found || is<ExprLambda>(inner)) return inner;
            found = acts(inner);
            return found ? inner : w.baseExpr(inner);
        };
        walk.expr(e);
        return found;
    }
};

/** A walk over an inline body in the order it is evaluated, finding whether its arguments may be evaluated where it names them. */
struct Placement {
    Deeds deeds;
    /** The parameters whose arguments do something, each with its place among the arguments. */
    OrderedMap<std::string, size_t> acting;
    OrderedSet<std::string> parameters;
    OrderedMap<std::string, int32_t> uses;
    /** Whether what is being walked may be skipped, or done more than once. */
    int32_t maybe = 0;
    int32_t lambdas = 0;
    /** Whether the body has done something of its own yet. */
    bool acted = false;
    size_t last = 0;
    bool fits = true;

    void perhaps(const std::function<void()>& walk) {
        maybe++;
        walk();
        maybe--;
    }

    Expr expr(AstRewriter& w, const Expr& e) {
        if (!fits) return e;
        switch (e.kind()) {
            case ExprKind::Identifier: name(cast<ExprIdentifier>(e).name); return e;
            case ExprKind::Binary: {
                const ExprBinary& binary = cast<ExprBinary>(e);
                if (binary.op != TokenType::AND_AND && binary.op != TokenType::OR_OR) return w.baseExpr(e);
                w.expr(binary.left);
                perhaps([&] { w.expr(binary.right); });
                return e;
            }
            case ExprKind::NullCoalesce: {
                const ExprNullCoalesce& either = cast<ExprNullCoalesce>(e);
                w.expr(either.left);
                perhaps([&] { w.expr(either.right); });
                return e;
            }
            case ExprKind::IfExpr: {
                const ExprIfExpr& choice = cast<ExprIfExpr>(e);
                w.expr(choice.condition);
                perhaps([&] {
                    w.expr(choice.thenExpr);
                    w.expr(choice.elseExpr);
                });
                return e;
            }
            case ExprKind::Lambda:
                lambdas++;
                perhaps([&] { w.baseExpr(e); });
                lambdas--;
                return e;
            case ExprKind::SafeMember:
            case ExprKind::InlineForArgs:
                perhaps([&] { w.baseExpr(e); });
                return e;
            default: w.baseExpr(e);
        }
        if (deeds.acts(e)) acted = true;
        return e;
    }

    void name(const std::string& read) {
        const size_t* place = acting.get(read);
        if (!place) return;
        int32_t count = uses.getOrPut(read, 0) + 1;
        uses.set(read, count);
        if (count > 1 || maybe > 0 || acted || *place < last) fits = false;
        last = *place;
    }

    Stmt stmt(AstRewriter& w, const Stmt& s) {
        if (!fits) return s;
        switch (s.kind()) {
            // It would leave the caller.
            case StmtKind::Return:
                if (lambdas == 0) fits = false;
                return w.baseStmt(s);
            case StmtKind::If:
                w.expr(cast<StmtIf>(s).condition);
                perhaps([&] {
                    w.stmts(cast<StmtIf>(s).thenBranch);
                    if (cast<StmtIf>(s).elseBranch) w.stmts(*cast<StmtIf>(s).elseBranch);
                });
                return s;
            case StmtKind::VarDecl:
            case StmtKind::FinDecl:
            case StmtKind::LetDecl:
            case StmtKind::ExprStmt:
            case StmtKind::Assert:
            case StmtKind::Trace:
            case StmtKind::InlineTrace:
                return w.baseStmt(s);
            case StmtKind::Assignment:
            case StmtKind::Exchange:
                w.baseStmt(s);
                acted = true;
                return s;
            // No argument is written into any other statement.
            default:
                if (mentionsParameter(s)) fits = false;
                return s;
        }
    }

    bool mentionsParameter(const Stmt& s) {
        bool found = false;
        AstRewriter walk(deeds.evaluator.arena);
        walk.onExpr = [&](AstRewriter& w, const Expr& e) {
            const ExprIdentifier* id = as<ExprIdentifier>(e);
            found = found || (id && parameters.contains(id->name));
            return found ? e : w.baseExpr(e);
        };
        walk.stmts({s});
        return found;
    }
};

/** Whether [type] is written in one of [params]. */
bool mentions(Arena& arena, const TypeRef& type, const std::unordered_set<std::string>& params) {
    bool found = false;
    AstRewriter walk(arena);
    walk.onTypeRef = [&](AstRewriter& w, const TypeRef& ref) {
        const TypeRefNamed* named = as<TypeRefNamed>(ref);
        found = found || (named && params.count(named->name));
        return w.baseTypeRef(ref);
    };
    walk.typeRef(type);
    return found;
}

}  // namespace

/** Whether [body], of the inline function [decl], means the same in place of a call with [args]. */
bool CtfeEvaluator::fitsInPlace(const FuncDecl& decl, const std::vector<Stmt>& body, const std::vector<Expr>& args, const Program& program) {
    Placement placement{Deeds{*this, program}, {}, {}, {}};
    std::unordered_set<std::string> given;
    for (size_t i = 0; i < decl.params.size(); i++) {
        placement.parameters.add(decl.params[i].name);
        const Expr& argument = i < args.size() ? args[i] : decl.params[i].defaultValue;
        if (!argument) continue;
        if (placement.deeds.any(argument)) placement.acting.set(decl.params[i].name, i);
        for (const std::string& name : InlineCallables::BodyNames::of(arena, {make(arena, StmtExprStmt{argument, 0, 0})}).mentioned) given.insert(name);
    }
    AstRewriter walk(arena);
    walk.onExpr = [&](AstRewriter& w, const Expr& e) { return placement.expr(w, e); };
    walk.onStmt = [&](AstRewriter& w, const Stmt& s) { return placement.stmt(w, s); };
    walk.stmts(body);
    if (!placement.fits) return false;
    // An argument nobody names would not be evaluated at all.
    if (placement.uses.size() != placement.acting.size()) return false;
    // A name means one thing in the body and may mean another where it is put, or the other way round.
    InlineCallables::BodyNames names = InlineCallables::BodyNames::of(arena, body);
    for (const std::string& name : names.declared) {
        if (given.count(name)) return false;
    }
    return std::none_of(names.mentioned.begin(), names.mentioned.end(), [&](const std::string& name) {
        return enclosingNames.contains(name) && !names.declared.count(name) && !placement.parameters.contains(name);
    });
}

/**
 * A call of the generic inline function [decl] as a function of its own: a copy with the types [call] gives it. Nothing where
 * it is called as it is, or not yet known at what types.
 */
Expr CtfeEvaluator::callOfCopy(const FuncDecl& decl, const ExprCall& call, const std::vector<Expr>& args, const Program& program) {
    if (decl.typeParams.empty() || decl.body.empty() || call.typeArgs.size() != decl.typeParams.size()) return Expr{};
    if (std::any_of(decl.params.begin(), decl.params.end(), InlineCallables::isInlineParam)) return Expr{};
    if (std::any_of(call.typeArgs.begin(), call.typeArgs.end(), [&](const TypeRef& type) { return mentions(arena, type, openTypeParams); })) return Expr{};
    if (std::any_of(call.typeArgs.begin(), call.typeArgs.end(), [&](const TypeRef& type) { return mentions(arena, type, erasedTypeParams); })) {
        // Called with the types its caller does not know either, the body must not ask for their names.
        foldTypeNames(decl.body, decl, call, program);
        return Expr{};
    }
    const FunctionSymbol* symbol = table.lookupFunction(decl.name);
    if (!symbol) return Expr{};
    std::string name = MonoNames::mangle(decl.name, call.typeArgs);
    if (!table.lookupFunction(name)) {
        FuncDecl told = decl;
        told.body = foldTypeNames(decl.body, decl, call, program);
        TypedCopy copy = typedCopy(arena, told, *symbol, name, call.typeArgs, program.typeFunctions);
        copy.decl.isInline = false;
        copy.decl.precompiled = false;
        copy.symbol.isInline = false;
        table.defineFunction(std::move(copy.symbol));
        madeFunctions.push_back(make(arena, TopLevelFunc{std::move(copy.decl)}));
    }
    ExprCall made = call;
    made.callee = name;
    made.typeArgs.clear();
    made.args = args;
    return make(arena, std::move(made));
}

}  // namespace azora
