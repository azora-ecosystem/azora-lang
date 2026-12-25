// Parser: a `when` used as a value whose branches hold statements or name the
// parts of a case. It becomes a binding that holds nothing yet and a `when`
// that gives it one, both in front of the statement that reads it.
#include "frontend/parser.h"

#include "base/failure.h"
#include "base/text.h"
#include "frontend/ast_rewriter.h"
#include "frontend/ast_util.h"
#include "frontend/local_names.h"

#include <algorithm>

namespace azora {

namespace {

/** Every name [statements] and [exprs] read or write. */
OrderedSet<std::string> namesIn(Arena& arena, const std::vector<Stmt>& statements, const std::vector<Expr>& exprs) {
    OrderedSet<std::string> names;
    AstRewriter walk(arena);
    walk.onExpr = [&](AstRewriter& w, const Expr& e) {
        if (const ExprIdentifier* id = as<ExprIdentifier>(e)) names.add(id->name);
        if (const ExprCall* call = as<ExprCall>(e)) names.add(call->callee);
        return w.baseExpr(e);
    };
    walk.onStmt = [&](AstRewriter& w, const Stmt& s) {
        if (const StmtAssignment* assigned = as<StmtAssignment>(s)) names.add(assigned->name);
        return w.baseStmt(s);
    };
    walk.stmts(statements);
    for (const Expr& e : exprs) walk.expr(e);
    return names;
}

/** The name a binding of the block's own gives a value it owns; empty for a borrow of what something else owns. */
std::string ownedBy(const Stmt& stmt) {
    auto owner = [](const auto& binding) {
        const ExprIsolated* borrow = as<ExprIsolated>(binding.initializer);
        bool borrows = is<TypeRefReference>(binding.type.ref) || (borrow && borrow->op != OwnershipOp::TAKE);
        return borrows || binding.lazy ? std::string() : binding.name;
    };
    if (const StmtFinDecl* s = as<StmtFinDecl>(stmt)) return owner(*s);
    if (const StmtLetDecl* s = as<StmtLetDecl>(stmt)) return owner(*s);
    if (const StmtVarDecl* s = as<StmtVarDecl>(stmt)) return owner(*s);
    return "";
}

}  // namespace

/**
 * What a `when` with these branches gives: a read of the binding that they write, put before the statement. One that asks
 * a condition in each branch, without a subject, is a chain of `if`s, where a tested optional is what it holds.
 */
Expr Parser::valueOfWhen(const Expr& scrutinee, const WhenParts<WhenValue>& parts, const Token& start, bool guardForm) {
    std::string name = WHEN_VALUE + str(forExprCounter++);
    ValueKinds kinds;
    auto bodyOf = [&](const WhenValue& branch) {
        std::vector<Stmt> body = branch.body;
        if (!branch.value) return body;
        ValueKinds own = valueKinds(branch.value);
        kinds = {kinds.shared || own.shared, kinds.exclusive || own.exclusive, kinds.owned || own.owned};
        StmtAssignment assignment;
        assignment.name = name;
        assignment.value = branch.value;
        assignment.line = branch.value.line();
        assignment.column = branch.value.column();
        Stmt given = make(arena, assignment);
        typeForValues(body, given);
        body.push_back(given);
        return body;
    };
    std::optional<std::vector<Stmt>> otherwise;
    if (parts.elseBody) otherwise = bodyOf(*parts.elseBody);
    if (guardForm) {
        std::vector<std::vector<Stmt>> bodies;
        for (const WhenValue& branch : parts.bodies) bodies.push_back(bodyOf(branch));
        otherwise = guarded(parts.patterns, bodies, otherwise);
    } else {
        StmtWhen choice;
        choice.scrutinee = scrutinee;
        for (size_t i = 0; i < parts.patterns.size(); i++) {
            choice.branches.push_back(WhenBranch{parts.patterns[i], bodyOf(parts.bodies[i]), start.line, start.column});
        }
        choice.elseBranch = otherwise;
        choice.line = start.line;
        choice.column = start.column;
        choice.givesValue = true;
        otherwise = {make(arena, choice)};
    }
    if (!kinds.lent() && !kinds.owned) fail("no branch of the 'when' at line " + str(start.line) + " gives a value: each of them leaves");
    StmtVarDecl binding;
    binding.name = name;
    binding.initializer = make(arena, ExprNullLiteral{start.line, start.column});
    binding.line = start.line;
    binding.column = start.column;
    binding.late = true;
    pendingPrelude.push_back(make(arena, binding));
    pendingPrelude.insert(pendingPrelude.end(), otherwise->begin(), otherwise->end());
    Expr read = make(arena, ExprIdentifier{name, start.line, start.column, u16len(name)});
    // A borrow is lent on, and a value is given away.
    OwnershipOp op = kinds.owned ? OwnershipOp::TAKE : kinds.exclusive ? OwnershipOp::BORROW : OwnershipOp::SHARE;
    return make(arena, ExprIsolated{.value = read, .line = start.line, .column = start.column, .op = op});
}

/** Whether evaluating [subject] runs code or moves a value: a name, a field, an element and an operation on those are only read. */
bool Parser::runsCode(const Expr& subject) {
    bool runs = false;
    AstRewriter walk(arena);
    walk.onExpr = [&](AstRewriter& w, const Expr& e) {
        const ExprInferredMember* made = as<ExprInferredMember>(e);
        const ExprIsolated* moved = as<ExprIsolated>(e);
        runs = runs || is<ExprCall>(e) || is<ExprMethodCall>(e) || (made && made->ctorArgs) || (moved && moved->op == OwnershipOp::TAKE) ||
               is<ExprIncDec>(e) || is<ExprAwait>(e) || is<ExprAlloc>(e) || is<ExprInject>(e) || is<ExprMetaInvoke>(e);
        return runs ? e : w.baseExpr(e);
    };
    walk.expr(subject);
    return runs;
}

/** A `when` that asks a condition in each branch as the `if`s it stands for, where a tested optional is what it holds. */
std::optional<std::vector<Stmt>> Parser::guarded(const std::vector<std::vector<Expr>>& conditions, const std::vector<std::vector<Stmt>>& bodies,
                                                 const std::optional<std::vector<Stmt>>& elseBody) {
    std::optional<std::vector<Stmt>> otherwise = elseBody;
    for (size_t i = conditions.size(); i-- > 0;) {
        Expr condition = conditions[i].front();
        for (size_t j = 1; j < conditions[i].size(); j++) {
            condition = make(arena, ExprBinary{condition, TokenType::OR_OR, conditions[i][j], condition.line()});
        }
        otherwise = {make(arena, StmtIf{condition, bodies[i], otherwise, condition.line(), condition.column()})};
    }
    return otherwise;
}

/** A `when` that is a statement, or what a function returns, with [parts] for its branches. */
Stmt Parser::whenStatement(const WhenHead& head, const WhenParts<std::vector<Stmt>>& parts, const Token& start) {
    if (head.guard && !parts.patterns.empty()) return guarded(parts.patterns, parts.bodies, parts.elseBody)->front();
    return make(arena, StmtWhen{head.scrutinee, whenBranches(parts, start), parts.elseBody, start.line, start.column});
}

/**
 * Whether [value] names what [body] made and still holds alone, so that it can be given away as the block ends. What a
 * closure or a `defer` of the block's also names stays where it is.
 */
bool Parser::isOwnOf(const std::vector<Stmt>& body, const Expr& value) {
    const ExprIdentifier* id = as<ExprIdentifier>(value);
    if (!id || std::none_of(body.begin(), body.end(), [&](const Stmt& s) { return ownedBy(s) == id->name; })) return false;
    bool shared = false;
    AstRewriter walk(arena);
    walk.onExpr = [&](AstRewriter& w, const Expr& e) {
        if (const ExprLambda* closure = as<ExprLambda>(e)) shared = shared || namesIn(arena, closure->body, {}).contains(id->name);
        return w.baseExpr(e);
    };
    walk.onStmt = [&](AstRewriter& w, const Stmt& s) {
        if (const StmtDefer* later = as<StmtDefer>(s)) shared = shared || namesIn(arena, later->body, {}).contains(id->name);
        return w.baseStmt(s);
    };
    walk.stmts(body);
    return !shared;
}

/**
 * `place = when …`, whose binding and `when` are the last of [before]: each branch assigns to the place itself, which also
 * says what a `.Name` in it means. Not where a branch has a name of its own that the place is written with.
 */
bool Parser::giveInBranches(std::vector<Stmt>& before, Stmt& stmt) {
    if (before.size() < 2) return false;
    const StmtVarDecl* binding = as<StmtVarDecl>(before[before.size() - 2]);
    if (!binding || !binding->late || !assigning(stmt, binding->name, binding->initializer)) return false;
    OrderedSet<std::string> own = localNamesDeclaredIn({before.back()});
    if (const StmtWhen* choice = as<StmtWhen>(before.back())) {
        for (const WhenBranch& branch : choice->branches) {
            for (const std::string& name : namesIn(arena, {}, branch.patterns)) own.add(name);
        }
    }
    for (const std::string& name : namesIn(arena, {stmt}, {})) {
        if (own.contains(name)) return false;
    }
    AstRewriter rewrite(arena);
    rewrite.onStmt = [&](AstRewriter& w, const Stmt& s) -> Stmt {
        const StmtAssignment* given = as<StmtAssignment>(s);
        return given && given->name == binding->name ? *assigning(stmt, binding->name, given->value) : w.baseStmt(s);
    };
    stmt = rewrite.stmt(before.back());
    before.resize(before.size() - 2);
    return true;
}

}  // namespace azora
