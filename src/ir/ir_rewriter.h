// One walk over IR code that makes other code of it, for the passes that change
// a few expressions and keep the rest as it is.
#pragma once

#include "base/arena.h"
#include "ir/ir.h"

#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace azora {
namespace IrRewriting {

using Stmts = std::vector<IrStmt>;

/** A local's declaration, whichever keyword wrote it. */
struct Local {
    std::string name;
    IrType type;
    IrExpr initializer;
    bool ownsValue = false;
    /** Evaluated later or more than once: lazy and reactive locals. */
    bool deferred = false;
    /** Evaluated by the first read alone. */
    bool lazy = false;
};

inline std::optional<Local> localOf(const IrStmt& stmt) {
    if (const IrStmtVarDecl* d = as<IrStmtVarDecl>(stmt)) return Local{d->name, d->type, d->initializer, d->ownsValue, d->lazy || d->reactiveLifetime, d->lazy && !d->reactiveLifetime};
    if (const IrStmtFinDecl* d = as<IrStmtFinDecl>(stmt)) return Local{d->name, d->type, d->initializer, d->ownsValue, d->lazy || d->reactiveLifetime, d->lazy && !d->reactiveLifetime};
    if (const IrStmtLetDecl* d = as<IrStmtLetDecl>(stmt)) return Local{d->name, d->type, d->initializer, d->ownsValue, d->lazy || d->reactiveLifetime, d->lazy && !d->reactiveLifetime};
    return std::nullopt;
}

/** Rewrites code, asking first what stands for each expression and each name it declares or assigns. */
struct Rewriter {
    Arena& arena;
    /** What stands for an expression; none to look inside it. */
    std::function<IrExpr(const IrExpr&)> instead;
    /** The name a local goes by; none where it cannot be followed. */
    std::function<std::optional<std::string>(const std::string&, bool declared)> named;
    /** What stands for a block once its own code was rewritten. */
    std::function<Stmts(Stmts)> block;
    /** What stands for a declaration; none for the usual. */
    std::function<IrStmt(const IrStmt&, const Local&)> declaration;
    /** Whether a reactive effect is gone into; the names it follows stay as they are. */
    bool entersEffects = false;
    /** Something could not be rewritten: the result means nothing. */
    bool refused = false;

    std::string name(const std::string& old, bool declared) {
        if (!named) return old;
        std::optional<std::string> now = named(old, declared);
        if (!now) refused = true;
        return now.value_or(old);
    }

    std::vector<IrExpr> all(std::vector<IrExpr> exprs) {
        for (IrExpr& e : exprs) e = expr(e);
        return exprs;
    }

    Stmts all(const Stmts& stmts) {
        Stmts out;
        for (const IrStmt& s : stmts) {
            if (refused) return stmts;
            out.push_back(stmt(s));
        }
        return block ? block(std::move(out)) : out;
    }

    std::optional<Stmts> all(const std::optional<Stmts>& stmts) {
        if (!stmts) return std::nullopt;
        return all(*stmts);
    }

    IrExpr expr(const IrExpr& e) {
        if (!e || refused) return e;
        if (IrExpr other = instead(e)) return other;
        switch (e.kind()) {
            case IrExprKind::None:
            case IrExprKind::UnitLiteral:
            case IrExprKind::IntLiteral:
            case IrExprKind::DoubleLiteral:
            case IrExprKind::StringLiteral:
            case IrExprKind::EnumLiteral:
            case IrExprKind::BoolLiteral:
            case IrExprKind::CharLiteral:
            case IrExprKind::Var:
                return e;
            case IrExprKind::Binary: {
                IrExprBinary c = cast<IrExprBinary>(e);
                c.left = expr(c.left);
                c.right = expr(c.right);
                return make(arena, std::move(c));
            }
            case IrExprKind::Unary: {
                IrExprUnary c = cast<IrExprUnary>(e);
                c.operand = expr(c.operand);
                return make(arena, std::move(c));
            }
            case IrExprKind::IncDec: {
                IrExprIncDec c = cast<IrExprIncDec>(e);
                std::string now = name(c.target->name, false);
                if (now != c.target->name) c.target = make(arena, IrExprVar{now, c.target->type});
                return make(arena, std::move(c));
            }
            case IrExprKind::Call: {
                IrExprCall c = cast<IrExprCall>(e);
                c.args = all(std::move(c.args));
                c.receiver = expr(c.receiver);
                return make(arena, std::move(c));
            }
            case IrExprKind::MethodCall: {
                IrExprMethodCall c = cast<IrExprMethodCall>(e);
                c.target = expr(c.target);
                c.args = all(std::move(c.args));
                return make(arena, std::move(c));
            }
            case IrExprKind::ArrayLiteral: {
                IrExprArrayLiteral c = cast<IrExprArrayLiteral>(e);
                c.elements = all(std::move(c.elements));
                return make(arena, std::move(c));
            }
            case IrExprKind::SetLit: {
                IrExprSetLit c = cast<IrExprSetLit>(e);
                c.elements = all(std::move(c.elements));
                return make(arena, std::move(c));
            }
            case IrExprKind::TupleLit: {
                IrExprTupleLit c = cast<IrExprTupleLit>(e);
                c.elements = all(std::move(c.elements));
                return make(arena, std::move(c));
            }
            case IrExprKind::VariantLit: {
                IrExprVariantLit c = cast<IrExprVariantLit>(e);
                c.elements = all(std::move(c.elements));
                return make(arena, std::move(c));
            }
            case IrExprKind::StructCtor: {
                IrExprStructCtor c = cast<IrExprStructCtor>(e);
                c.args = all(std::move(c.args));
                return make(arena, std::move(c));
            }
            case IrExprKind::MapLit: {
                IrExprMapLit c = cast<IrExprMapLit>(e);
                for (auto& [key, value] : c.entries) {
                    key = expr(key);
                    value = expr(value);
                }
                return make(arena, std::move(c));
            }
            case IrExprKind::Index: {
                IrExprIndex c = cast<IrExprIndex>(e);
                c.target = expr(c.target);
                c.index = expr(c.index);
                return make(arena, std::move(c));
            }
            case IrExprKind::Member: {
                IrExprMember c = cast<IrExprMember>(e);
                c.target = expr(c.target);
                return make(arena, std::move(c));
            }
            case IrExprKind::TupleAccess: {
                IrExprTupleAccess c = cast<IrExprTupleAccess>(e);
                c.target = expr(c.target);
                return make(arena, std::move(c));
            }
            case IrExprKind::StringTemplate: {
                IrExprStringTemplate c = cast<IrExprStringTemplate>(e);
                for (IrTemplatePart& p : c.parts) {
                    if (!p.isLiteral) p.expr = expr(p.expr);
                }
                return make(arena, std::move(c));
            }
            case IrExprKind::CatchExpr: {
                IrExprCatchExpr c = cast<IrExprCatchExpr>(e);
                c.expr = expr(c.expr);
                c.fallback = expr(c.fallback);
                return make(arena, std::move(c));
            }
            case IrExprKind::IfExpr: {
                IrExprIfExpr c = cast<IrExprIfExpr>(e);
                c.condition = expr(c.condition);
                c.thenExpr = expr(c.thenExpr);
                c.elseExpr = expr(c.elseExpr);
                return make(arena, std::move(c));
            }
            case IrExprKind::NumCast: {
                IrExprNumCast c = cast<IrExprNumCast>(e);
                c.value = expr(c.value);
                return make(arena, std::move(c));
            }
            case IrExprKind::EnumToString: {
                IrExprEnumToString c = cast<IrExprEnumToString>(e);
                c.value = expr(c.value);
                return make(arena, std::move(c));
            }
            case IrExprKind::Await: {
                IrExprAwait c = cast<IrExprAwait>(e);
                c.value = expr(c.value);
                return make(arena, std::move(c));
            }
            case IrExprKind::Spread: {
                IrExprSpread c = cast<IrExprSpread>(e);
                c.array = expr(c.array);
                return make(arena, std::move(c));
            }
            case IrExprKind::SlotPattern: {
                for (const std::string& b : cast<IrExprSlotPattern>(e).bindings) name(b, true);
                return e;
            }
            default:
                // A closure, whose captures go by name: `instead` says what becomes of one.
                refused = true;
                return e;
        }
    }

    IrStmt stmt(const IrStmt& s) {
        if (std::optional<Local> local = localOf(s)) {
            if (declaration) {
                if (IrStmt other = declaration(s, *local)) return other;
            }
            IrExpr value = expr(local->initializer);
            std::string now = name(local->name, true);
            auto same = [&](auto c) {
                c.name = now;
                c.initializer = value;
                return IrStmt(make(arena, std::move(c)));
            };
            if (const IrStmtVarDecl* d = as<IrStmtVarDecl>(s)) return same(*d);
            if (const IrStmtFinDecl* d = as<IrStmtFinDecl>(s)) return same(*d);
            return same(cast<IrStmtLetDecl>(s));
        }
        switch (s.kind()) {
            case IrStmtKind::None:
            case IrStmtKind::Break:
            case IrStmtKind::Continue:
                return s;
            case IrStmtKind::Assignment: {
                IrStmtAssignment c = cast<IrStmtAssignment>(s);
                c.value = expr(c.value);
                c.name = name(c.name, false);
                return make(arena, std::move(c));
            }
            case IrStmtKind::Exchange: {
                IrStmtExchange c = cast<IrStmtExchange>(s);
                c.left = expr(c.left);
                c.right = expr(c.right);
                return make(arena, std::move(c));
            }
            case IrStmtKind::IndexAssign: {
                IrStmtIndexAssign c = cast<IrStmtIndexAssign>(s);
                c.target = expr(c.target);
                c.index = expr(c.index);
                c.value = expr(c.value);
                return make(arena, std::move(c));
            }
            case IrStmtKind::MemberAssign: {
                IrStmtMemberAssign c = cast<IrStmtMemberAssign>(s);
                c.target = expr(c.target);
                c.value = expr(c.value);
                return make(arena, std::move(c));
            }
            case IrStmtKind::Return: {
                IrStmtReturn c = cast<IrStmtReturn>(s);
                c.value = expr(c.value);
                return make(arena, std::move(c));
            }
            case IrStmtKind::ExprStmt: {
                IrStmtExprStmt c = cast<IrStmtExprStmt>(s);
                c.expr = expr(c.expr);
                return make(arena, std::move(c));
            }
            case IrStmtKind::Throw: {
                IrStmtThrow c = cast<IrStmtThrow>(s);
                c.value = expr(c.value);
                return make(arena, std::move(c));
            }
            case IrStmtKind::Yield: {
                IrStmtYield c = cast<IrStmtYield>(s);
                c.value = expr(c.value);
                return make(arena, std::move(c));
            }
            case IrStmtKind::Assert: {
                IrStmtAssert c = cast<IrStmtAssert>(s);
                c.condition = expr(c.condition);
                c.message = expr(c.message);
                return make(arena, std::move(c));
            }
            case IrStmtKind::Trace: {
                IrStmtTrace c = cast<IrStmtTrace>(s);
                c.level = expr(c.level);
                c.message = expr(c.message);
                c.displayLevel = expr(c.displayLevel);
                return make(arena, std::move(c));
            }
            case IrStmtKind::If: {
                IrStmtIf c = cast<IrStmtIf>(s);
                c.condition = expr(c.condition);
                c.thenBranch = all(c.thenBranch);
                c.elseBranch = all(c.elseBranch);
                return make(arena, std::move(c));
            }
            case IrStmtKind::Scope: {
                IrStmtScope c = cast<IrStmtScope>(s);
                c.body = all(c.body);
                return make(arena, std::move(c));
            }
            case IrStmtKind::While: {
                IrStmtWhile c = cast<IrStmtWhile>(s);
                c.condition = expr(c.condition);
                c.body = all(c.body);
                return make(arena, std::move(c));
            }
            case IrStmtKind::Loop: {
                IrStmtLoop c = cast<IrStmtLoop>(s);
                c.body = all(c.body);
                return make(arena, std::move(c));
            }
            case IrStmtKind::For: {
                IrStmtFor c = cast<IrStmtFor>(s);
                c.start = expr(c.start);
                c.end = expr(c.end);
                c.step = expr(c.step);
                c.counter = name(c.counter, true);
                if (c.indexName) c.indexName = name(*c.indexName, true);
                c.body = all(c.body);
                return make(arena, std::move(c));
            }
            case IrStmtKind::ForEach: {
                IrStmtForEach c = cast<IrStmtForEach>(s);
                c.iterable = expr(c.iterable);
                c.elem = name(c.elem, true);
                if (c.indexName) c.indexName = name(*c.indexName, true);
                c.body = all(c.body);
                return make(arena, std::move(c));
            }
            case IrStmtKind::When: {
                IrStmtWhen c = cast<IrStmtWhen>(s);
                c.scrutinee = expr(c.scrutinee);
                for (IrWhenBranch& b : c.branches) {
                    b.patterns = all(std::move(b.patterns));
                    b.body = all(b.body);
                }
                c.elseBranch = all(c.elseBranch);
                return make(arena, std::move(c));
            }
            case IrStmtKind::Try: {
                IrStmtTry c = cast<IrStmtTry>(s);
                c.body = all(c.body);
                if (c.catchName) c.catchName = name(*c.catchName, true);
                c.catchBody = all(c.catchBody);
                return make(arena, std::move(c));
            }
            case IrStmtKind::Defer: {
                IrStmtDefer c = cast<IrStmtDefer>(s);
                c.body = all(c.body);
                return make(arena, std::move(c));
            }
            case IrStmtKind::Effect: {
                if (!entersEffects) {
                    refused = true;
                    return s;
                }
                IrStmtEffect c = cast<IrStmtEffect>(s);
                c.condition = expr(c.condition);
                c.body = all(c.body);
                return make(arena, std::move(c));
            }
            default:
                refused = true;
                return s;
        }
    }
};

}  // namespace IrRewriting
}  // namespace azora
