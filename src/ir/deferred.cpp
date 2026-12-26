// The `defer`s of a function and the loops they stand in (see deferred.h).
#include "ir/deferred.h"

#include "ir/ir_optimizer.h"

#include <functional>

namespace azora {
namespace Deferred {

namespace {

using Stmts = std::vector<IrStmt>;

/** Calls [visit] with each block of [stmt]. What a `defer` holds runs later, so it is none of them. */
void eachBlock(const IrStmt& stmt, const std::function<void(const Stmts&)>& visit) {
    switch (stmt.kind()) {
    case IrStmtKind::If: {
        const IrStmtIf& s = cast<IrStmtIf>(stmt);
        visit(s.thenBranch);
        if (s.elseBranch) visit(*s.elseBranch);
        break;
    }
    case IrStmtKind::Scope: visit(cast<IrStmtScope>(stmt).body); break;
    case IrStmtKind::While: visit(cast<IrStmtWhile>(stmt).body); break;
    case IrStmtKind::For: visit(cast<IrStmtFor>(stmt).body); break;
    case IrStmtKind::ForEach: visit(cast<IrStmtForEach>(stmt).body); break;
    case IrStmtKind::Loop: visit(cast<IrStmtLoop>(stmt).body); break;
    case IrStmtKind::When: {
        const IrStmtWhen& s = cast<IrStmtWhen>(stmt);
        for (const IrWhenBranch& branch : s.branches) visit(branch.body);
        if (s.elseBranch) visit(*s.elseBranch);
        break;
    }
    case IrStmtKind::Try: {
        const IrStmtTry& s = cast<IrStmtTry>(stmt);
        visit(s.body);
        if (s.catchBody) visit(*s.catchBody);
        break;
    }
    default: break;
    }
}

const Stmts* loopBody(const IrStmt& stmt) {
    switch (stmt.kind()) {
    case IrStmtKind::While: return &cast<IrStmtWhile>(stmt).body;
    case IrStmtKind::For: return &cast<IrStmtFor>(stmt).body;
    case IrStmtKind::ForEach: return &cast<IrStmtForEach>(stmt).body;
    case IrStmtKind::Loop: return &cast<IrStmtLoop>(stmt).body;
    default: return nullptr;
    }
}

/** A variable of a loop, and what its values are read from: it may show a place in that. */
struct Declared {
    Kept variable;
    std::vector<IrExpr> from;
};
using Names = OrderedMap<std::string, Declared>;

IrType elementOf(const IrType& walked) {
    if (const IrTypeArray* array = irAs<IrTypeArray>(walked)) return array->element;
    if (const IrTypeSet* set = irAs<IrTypeSet>(walked)) return set->element;
    return IrTypes::any();
}

/** Adds the variables [stmt] declares, those of its blocks included. */
void declaredBy(const IrStmt& stmt, Names& names) {
    auto add = [&](const std::string& name, const IrType& type, const IrExpr& from, bool lazy = false) {
        names.set(name, Declared{Kept{name, type, lazy}, from ? std::vector<IrExpr>{from} : std::vector<IrExpr>{}});
    };
    switch (stmt.kind()) {
    case IrStmtKind::VarDecl: {
        const IrStmtVarDecl& s = cast<IrStmtVarDecl>(stmt);
        if (!s.reactiveLifetime) add(s.name, s.type, s.initializer, s.lazy);
        break;
    }
    case IrStmtKind::FinDecl: {
        const IrStmtFinDecl& s = cast<IrStmtFinDecl>(stmt);
        if (!s.reactiveLifetime) add(s.name, s.type, s.initializer, s.lazy);
        break;
    }
    case IrStmtKind::LetDecl: {
        const IrStmtLetDecl& s = cast<IrStmtLetDecl>(stmt);
        if (!s.reactiveLifetime) add(s.name, s.type, s.initializer, s.lazy);
        break;
    }
    case IrStmtKind::For: {
        const IrStmtFor& s = cast<IrStmtFor>(stmt);
        add(s.counter, IrTypes::intType(), IrExpr{});
        if (s.indexName) add(*s.indexName, IrTypes::intType(), IrExpr{});
        break;
    }
    case IrStmtKind::ForEach: {
        const IrStmtForEach& s = cast<IrStmtForEach>(stmt);
        add(s.elem, elementOf(typeOf(s.iterable)), s.iterable);
        if (s.indexName) add(*s.indexName, IrTypes::intType(), IrExpr{});
        break;
    }
    case IrStmtKind::When: {
        const IrStmtWhen& s = cast<IrStmtWhen>(stmt);
        for (const IrWhenBranch& branch : s.branches) {
            for (const IrExpr& pattern : branch.patterns) {
                const IrExprSlotPattern* parts = as<IrExprSlotPattern>(pattern);
                for (size_t i = 0; parts && i < parts->bindings.size(); i++) {
                    add(parts->bindings[i], i < parts->bindingTypes.size() ? parts->bindingTypes[i] : IrTypes::any(), s.scrutinee);
                }
            }
        }
        break;
    }
    case IrStmtKind::Try: {
        const IrStmtTry& s = cast<IrStmtTry>(stmt);
        if (s.catchName) add(*s.catchName, IrTypes::any(), IrExpr{});
        break;
    }
    default: break;
    }
    eachBlock(stmt, [&](const Stmts& block) {
        for (const IrStmt& inner : block) declaredBy(inner, names);
    });
}

/** Adds what [stmts] give the variables of [names] later on. */
void assignedIn(const Stmts& stmts, Names& names) {
    for (const IrStmt& stmt : stmts) {
        if (const IrStmtAssignment* given = as<IrStmtAssignment>(stmt)) {
            if (Declared* declared = names.get(given->name)) declared->from.push_back(given->value);
        }
        eachBlock(stmt, [&](const Stmts& block) { assignedIn(block, names); });
    }
}

void gather(const Stmts& stmts, std::vector<const IrStmtDefer*>& into) {
    for (const IrStmt& stmt : stmts) {
        if (const IrStmtDefer* defer = as<IrStmtDefer>(stmt)) into.push_back(defer);
        eachBlock(stmt, [&](const Stmts& block) { gather(block, into); });
    }
}

/** The loop [stmt], with the variables of a turn that its `defer`s look back at. */
Loop loopOf(const IrStmt& stmt, const Stmts& body, const std::vector<const IrStmtDefer*>& defers) {
    Loop loop{&body, false, {}, {}};
    IrOptimizer walker;
    std::vector<std::string> seen;
    for (const IrStmtDefer* defer : defers) {
        if (defer->ended) continue;
        loop.looksBack = true;
        for (const std::string& name : walker.referencedNames(defer->body).items) seen.push_back(name);
    }
    if (!loop.looksBack) return loop;
    Names names;
    declaredBy(stmt, names);
    OrderedSet<std::string> kept;
    assignedIn(body, names);
    // What is added on the way is looked at in turn.
    for (size_t i = 0; i < seen.size(); i++) {
        const std::string name = seen[i];
        const Declared* declared = names.get(name);
        if (!declared || !kept.add(name)) continue;
        loop.kept.push_back(declared->variable);
        for (const IrExpr& from : declared->from) {
            OrderedSet<std::string> read;
            walker.collectReferencedNamesFromExpr(from, read);
            for (const std::string& other : read.items) seen.push_back(other);
        }
    }
    return loop;
}

void gatherLoops(const Stmts& stmts, std::vector<Loop>& into) {
    for (const IrStmt& stmt : stmts) {
        if (const Stmts* body = loopBody(stmt)) {
            std::vector<const IrStmtDefer*> defers = in(*body);
            if (!defers.empty()) into.push_back(loopOf(stmt, *body, defers));
        }
        eachBlock(stmt, [&](const Stmts& block) { gatherLoops(block, into); });
    }
}

}  // namespace

std::vector<const IrStmtDefer*> in(const std::vector<IrStmt>& body) {
    std::vector<const IrStmtDefer*> found;
    gather(body, found);
    return found;
}

Plan planOf(const std::vector<IrStmt>& body) {
    Plan plan;
    plan.all = in(body);
    if (plan.all.empty()) return plan;
    gatherLoops(body, plan.loops);
    for (Loop& loop : plan.loops) {
        plan.listed = plan.listed || loop.looksBack;
        for (const IrStmtDefer* defer : in(*loop.body)) loop.defers.add(plan.indexOf(*defer));
    }
    return plan;
}

int32_t Plan::indexOf(const IrStmtDefer& stmt) const {
    for (size_t i = 0; i < all.size(); i++) {
        if (all[i] == &stmt) return (int32_t)i;
    }
    return -1;
}

int32_t Plan::loopOf(const std::vector<IrStmt>& body) const {
    for (size_t i = 0; i < loops.size(); i++) {
        if (loops[i].body == &body) return (int32_t)i;
    }
    return -1;
}

}  // namespace Deferred
}  // namespace azora
