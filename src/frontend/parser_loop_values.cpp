// Parser: `for … { … } else …` used as a value.
//
// Such a loop becomes a binding it writes and a loop, both placed before the statement that reads the value. Where the value is
// asked for only sometimes - in a branch of an `if`, after `&&` or `||` - the loop is placed under the same condition, which is
// then decided once, there.
#include "frontend/parser.h"

#include "base/failure.h"
#include "base/text.h"
#include "frontend/ast_rewriter.h"

#include <algorithm>

namespace azora {

namespace {

/** Whether [value] is what [temp] holds, or one of its branches is. */
bool yields(const Expr& value, const std::string& temp) {
    if (!value) return false;
    if (const ExprIdentifier* id = as<ExprIdentifier>(value)) return id->name == temp;
    if (const ExprGrouping* grouping = as<ExprGrouping>(value)) return yields(grouping->expr, temp);
    if (const ExprIsolated* taken = as<ExprIsolated>(value)) return taken->op == OwnershipOp::TAKE && yields(taken->value, temp);
    const ExprIfExpr* choice = as<ExprIfExpr>(value);
    return choice && (yields(choice->thenExpr, temp) || yields(choice->elseExpr, temp));
}

/** Whether [value] is a number written out, whose width is for its place to say. */
bool isWrittenNumber(const Expr& value) {
    if (const ExprUnary* minus = as<ExprUnary>(value)) return minus->op == TokenType::MINUS && isWrittenNumber(minus->operand);
    return is<ExprIntLiteral>(value) || is<ExprDoubleLiteral>(value);
}

/** Whether working [value] out does nothing and cannot fail, so that it may be done where nobody asks for it. */
bool isStill(const Expr& value) {
    switch (value.kind()) {
        case ExprKind::IntLiteral:
        case ExprKind::DoubleLiteral:
        case ExprKind::CharLiteral:
        case ExprKind::StringLiteral:
        case ExprKind::BoolLiteral:
        case ExprKind::NullLiteral:
        case ExprKind::Identifier: return true;
        case ExprKind::Grouping: return isStill(cast<ExprGrouping>(value).expr);
        case ExprKind::Unary: return isStill(cast<ExprUnary>(value).operand);
        case ExprKind::Member: return isStill(cast<ExprMember>(value).target);
        case ExprKind::InferredMember: return !cast<ExprInferredMember>(value).scopeCall;
        case ExprKind::Cast: return cast<ExprCast>(value).kind == CastKind::STATIC && isStill(cast<ExprCast>(value).expr);
        case ExprKind::Binary: {
            const ExprBinary& binary = cast<ExprBinary>(value);
            return binary.op != TokenType::SLASH && binary.op != TokenType::PERCENT && isStill(binary.left) && isStill(binary.right);
        }
        case ExprKind::ArrayLiteral: {
            const std::vector<Expr>& elements = cast<ExprArrayLiteral>(value).elements;
            return std::all_of(elements.begin(), elements.end(), isStill);
        }
        default: return false;
    }
}

/** The name [value] is, parentheses aside; empty where it is more than a name. */
std::string nameOf(const Expr& value) {
    if (const ExprGrouping* grouping = as<ExprGrouping>(value)) return nameOf(grouping->expr);
    const ExprIdentifier* id = as<ExprIdentifier>(value);
    return id ? id->name : "";
}

}  // namespace

/**
 * `for x in xs { … } else { value }` in expression position, lowered into a
 * binding the loop writes, placed in front of the statement that reads it.
 */
Expr Parser::parseForExpr() {
    Token start = peek();
    Stmt loop = parseFor(std::nullopt, false);
    StmtFor* forLoop = as<StmtFor>(loop);
    if (forLoop == nullptr) fail("a 'for' used as a value has one loop and one 'else' at line " + str(start.line));
    skipNewlines();
    consumeValueElse("Expected 'else' - a 'for' used as a value needs one for when nothing is produced");
    Expr fallback;
    if (match(TokenType::L_BRACE)) {
        skipNewlines();
        fallback = parseExpr();
        skipNewlines();
        consume(TokenType::R_BRACE, "Expected '}' after the else value");
    } else {
        // `... else -1` is equivalent to `... else { -1 }`.
        fallback = parseExpr();
    }
    std::string temp = "__for_value_" + str(forExprCounter++);
    std::pair<std::vector<Stmt>, bool> rewritten = rewriteForYields(forLoop->body, temp);
    if (!rewritten.second) {
        fail("a 'for' used as a value must produce one: no iteration of the loop at line " + str(start.line) +
             " ends in a value, so the answer could only ever be the 'else'");
    }
    StmtVarDecl binding;
    binding.name = temp;
    binding.initializer = fallback;
    binding.line = start.line;
    binding.column = start.column;
    pendingPrelude.push_back(make(arena, binding));
    StmtFor copy = *forLoop;
    copy.body = rewritten.first;
    pendingPrelude.push_back(make(arena, copy));
    return make(arena, ExprIdentifier{temp, start.line, start.column, u16len(temp)});
}

/**
 * Rewrites each value an iteration ends in into a write of [temp]; only a
 * *tail* expression is a value.
 */
std::pair<std::vector<Stmt>, bool> Parser::rewriteForYields(const std::vector<Stmt>& stmts, const std::string& temp) {
    if (stmts.empty()) return {stmts, false};
    std::pair<Stmt, bool> tail = rewriteForYield(stmts.back(), temp);
    std::vector<Stmt> out(stmts.begin(), stmts.end() - 1);
    out.push_back(tail.first);
    return {out, tail.second};
}

std::pair<Stmt, bool> Parser::rewriteForYield(const Stmt& stmt, const std::string& temp) {
    switch (stmt.kind()) {
        case StmtKind::ExprStmt: {
            const StmtExprStmt& s = cast<StmtExprStmt>(stmt);
            StmtAssignment assignment;
            assignment.name = temp;
            assignment.value = s.expr;
            assignment.line = s.line;
            assignment.column = s.column;
            StmtBreak stop;
            stop.line = s.line;
            stop.column = s.column;
            return {make(arena, StmtScope{.body = {make(arena, assignment), make(arena, stop)}, .line = s.line,
                                          .column = s.column, .length = s.length}),
                    true};
        }
        case StmtKind::If: {
            const StmtIf& s = cast<StmtIf>(stmt);
            std::pair<std::vector<Stmt>, bool> thenBranch = rewriteForYields(s.thenBranch, temp);
            std::optional<std::vector<Stmt>> elseBranch;
            bool elseProduces = false;
            if (s.elseBranch) {
                std::pair<std::vector<Stmt>, bool> r = rewriteForYields(*s.elseBranch, temp);
                elseBranch = r.first;
                elseProduces = r.second;
            }
            StmtIf copy = s;
            copy.thenBranch = thenBranch.first;
            copy.elseBranch = elseBranch;
            return {make(arena, copy), thenBranch.second || elseProduces};
        }
        case StmtKind::Scope: {
            StmtScope copy = cast<StmtScope>(stmt);
            std::pair<std::vector<Stmt>, bool> r = rewriteForYields(copy.body, temp);
            copy.body = r.first;
            return {make(arena, copy), r.second};
        }
        case StmtKind::Break: {
            const StmtBreak& s = cast<StmtBreak>(stmt);
            if (!s.value) return {stmt, false};
            StmtAssignment assignment;
            assignment.name = temp;
            assignment.value = s.value;
            assignment.line = s.line;
            assignment.column = s.column;
            StmtBreak stop;
            stop.label = s.label;
            stop.line = s.line;
            stop.column = s.column;
            stop.length = s.length;
            return {make(arena, StmtScope{.body = {make(arena, assignment), make(arena, stop)}, .line = s.line,
                                          .column = s.column, .length = s.length}),
                    true};
        }
        default:
            return {stmt, false};
    }
}

/** The statements put before this one since there were [mark] of them, taken back. */
std::vector<Stmt> Parser::takePreludeFrom(size_t mark) {
    std::vector<Stmt> taken(pendingPrelude.begin() + (std::ptrdiff_t)mark, pendingPrelude.end());
    pendingPrelude.resize(mark);
    return taken;
}

/**
 * Puts [loops] in [body], and what they write before it: a binding is made whether its loop runs or not, so its `else` value
 * must be one that costs nothing.
 */
void Parser::placeLoops(const std::vector<Stmt>& loops, std::vector<Stmt>& body) {
    for (const Stmt& s : loops) {
        const StmtVarDecl* binding = as<StmtVarDecl>(s);
        if (!binding) {
            body.push_back(s);
            continue;
        }
        if (!isStill(binding->initializer)) {
            fail("the 'else' value of the 'for' at line " + str(binding->line) +
                 " does something, and the 'for' stands where it may not be reached: name what it finds first, or 'return' it");
        }
        pendingPrelude.push_back(s);
    }
}

/** A new `var` before the statement that holds whether a condition did, false so far; and the statement that says it did. */
std::pair<Expr, Stmt> Parser::decision(int32_t line, int32_t column) {
    StmtVarDecl binding;
    binding.name = "__decided_" + str(forExprCounter++);
    binding.initializer = make(arena, ExprBoolLiteral{false, line, column});
    binding.line = line;
    binding.column = column;
    pendingPrelude.push_back(make(arena, binding));
    StmtAssignment holds;
    holds.name = binding.name;
    holds.value = make(arena, ExprBoolLiteral{true, line, column});
    holds.line = line;
    holds.column = column;
    return {make(arena, ExprIdentifier{binding.name, line, column, u16len(binding.name)}), make(arena, holds)};
}

/** `if condition then a else b`, where the loops of `a` and `b` are to run only in the branch they are in. */
Expr Parser::branchesWithLoops(const ExprIfExpr& choice, const std::vector<Stmt>& inThen, const std::vector<Stmt>& inElse) {
    auto [decided, holds] = decision(choice.line, choice.column);
    ExprIfExpr chosen = choice;
    chosen.condition = decided;
    // One loop is all there is, and its `else` value does something: that value stands in the branch, and the loop after it.
    const std::vector<Stmt>& only = inThen.empty() ? inElse : inThen;
    const StmtVarDecl* binding = as<StmtVarDecl>(only.front());
    const Expr& branch = inThen.empty() ? choice.elseExpr : choice.thenExpr;
    bool alone = (inThen.empty() || inElse.empty()) && only.size() == 2 && binding && binding->name == nameOf(branch);
    if (alone && !isStill(binding->initializer)) {
        pendingPrelude.push_back(make(arena, StmtIf{choice.condition, {holds}, std::nullopt, choice.line, choice.column}));
        (inThen.empty() ? chosen.elseExpr : chosen.thenExpr) = binding->initializer;
        StmtVarDecl typed = *binding;
        typed.initializer = make(arena, chosen);
        pendingPrelude.push_back(make(arena, typed));
        std::vector<Stmt> loop{only.back()}, none;
        pendingPrelude.push_back(make(arena, inThen.empty() ? StmtIf{decided, none, loop, choice.line, choice.column}
                                                            : StmtIf{decided, loop, std::nullopt, choice.line, choice.column}));
        return branch;
    }
    std::vector<Stmt> thenBody{holds}, elseBody;
    placeLoops(inThen, thenBody);
    placeLoops(inElse, elseBody);
    std::optional<std::vector<Stmt>> otherwise;
    if (!elseBody.empty()) otherwise = elseBody;
    pendingPrelude.push_back(make(arena, StmtIf{choice.condition, thenBody, otherwise, choice.line, choice.column}));
    // What the condition says of a name (`x != null`) the branch may count on; nothing has run since that could change it.
    if (inThen.empty() && isStill(choice.condition)) {
        chosen.condition = make(arena, ExprBinary{decided, TokenType::AND_AND, choice.condition, choice.line, choice.column});
    }
    return make(arena, chosen);
}

/** `left && right` or `left || right`, where the loops of `right`, put before the statement since [mark], run only if it is reached. */
Expr Parser::reachedWithLoops(const Expr& left, TokenType op, const Expr& right, size_t mark) {
    if (pendingPrelude.size() == mark) return make(arena, ExprBinary{left, op, right, left.line()});
    std::vector<Stmt> loops = takePreludeFrom(mark);
    auto [decided, holds] = decision(left.line(), left.column());
    std::vector<Stmt> body;
    placeLoops(loops, body);
    std::vector<Stmt> whereItHolds{holds};
    std::optional<std::vector<Stmt>> whereNot;
    if (op == TokenType::AND_AND) whereItHolds.insert(whereItHolds.end(), body.begin(), body.end());
    else whereNot = body;
    pendingPrelude.push_back(make(arena, StmtIf{left, whereItHolds, whereNot, left.line(), left.column()}));
    return make(arena, ExprBinary{decided, op, right, left.line()});
}

/** Refuses a loop used as a value, put before the statement since [mark], in [place], where it cannot run when it should. */
void Parser::refuseLoopsSince(size_t mark, const std::string& place) {
    if (pendingPrelude.size() == mark) return;
    const StmtVarDecl* binding = as<StmtVarDecl>(pendingPrelude[mark]);
    bool chooses = binding && binding->late;
    const StmtWhen* choice = chooses && mark + 1 < pendingPrelude.size() ? as<StmtWhen>(pendingPrelude[mark + 1]) : nullptr;
    std::string value = choice && runsCode(choice->scrutinee) ? "a 'when' that asks about what a call gives"
                        : chooses                             ? "a 'when' whose branches hold statements or name the parts of a case"
                                                              : "a 'for' used as a value";
    fail(value + " cannot stand in " + place + " at line " + str(pendingPrelude[mark].line()) + ": name what it " + (chooses ? "gives" : "finds") +
         " first, or 'return' it from a function");
}

/**
 * Gives the bindings that [before] holds for the `for`s and `when`s used as values in [stmt] the type of what they are for:
 * `var x: Double = for … else 0.0` finds a `Double`. An assignment writes no type, so there each value goes
 * straight to the place it is assigned to.
 */
void Parser::typeForValues(std::vector<Stmt>& before, Stmt& stmt) {
    giveInBranches(before, stmt);
    for (size_t i = 0; i + 1 < before.size(); i++) {
        const StmtVarDecl* binding = as<StmtVarDecl>(before[i]);
        if (!binding || (!binding->late && binding->name.rfind("__for_value_", 0) != 0)) continue;
        std::string temp = binding->name;
        TypeAnnotation type;
        if (const StmtVarDecl* s = as<StmtVarDecl>(stmt); s && yields(s->initializer, temp)) type = s->type;
        if (const StmtFinDecl* s = as<StmtFinDecl>(stmt); s && yields(s->initializer, temp)) type = s->type;
        if (const StmtLetDecl* s = as<StmtLetDecl>(stmt); s && yields(s->initializer, temp)) type = s->type;
        if (type.isExplicit()) {
            StmtVarDecl typed = *binding;
            typed.type = type;
            before[i] = make(arena, typed);
            continue;
        }
        if (binding->late || !isWrittenNumber(binding->initializer)) continue;
        // The last loop, whose value is all that is assigned.
        std::optional<Stmt> written = i + 2 == before.size() && is<StmtFor>(before[i + 1]) ? assigning(stmt, temp, Expr(binding->initializer)) : std::nullopt;
        if (!written) continue;
        std::string found = temp + "_found";
        Expr no = make(arena, ExprBoolLiteral{false, binding->line, binding->column});
        AstRewriter rewrite(arena);
        rewrite.onStmt = [&](AstRewriter& w, const Stmt& s) -> Stmt {
            const StmtAssignment* yielded = as<StmtAssignment>(s);
            if (!yielded || yielded->name != temp) return w.baseStmt(s);
            StmtAssignment known;
            known.name = found;
            known.value = make(arena, ExprBoolLiteral{true, yielded->line, yielded->column});
            known.line = yielded->line;
            known.column = yielded->column;
            return make(arena, StmtScope{.body = {*assigning(stmt, temp, yielded->value), make(arena, known)}, .line = yielded->line,
                                         .column = yielded->column});
        };
        StmtVarDecl flag;
        flag.name = found;
        flag.initializer = no;
        flag.line = binding->line;
        flag.column = binding->column;
        Expr missing = make(arena, ExprUnary{TokenType::BANG, make(arena, ExprIdentifier{found, flag.line, flag.column}), flag.line, flag.column});
        Stmt otherwise = make(arena, StmtIf{missing, {*written}, std::nullopt, flag.line, flag.column});
        before[i + 1] = rewrite.stmt(before[i + 1]);
        before[i] = make(arena, flag);
        stmt = otherwise;
    }
}

/** [stmt], an assignment of what [temp] holds, assigning [value] instead; nothing where it is no such assignment. */
std::optional<Stmt> Parser::assigning(const Stmt& stmt, const std::string& temp, const Expr& value) {
    auto holds = [&](const Expr& e) {
        const ExprIsolated* taken = as<ExprIsolated>(e);
        const ExprIdentifier* id = as<ExprIdentifier>(taken && taken->op == OwnershipOp::TAKE ? taken->value : e);
        return id && id->name == temp;
    };
    // `x += v` is written `x = x + v` by now.
    auto assigned = [&](const Expr& written, bool compound) -> Expr {
        if (holds(written)) return value;
        const ExprBinary* sum = compound ? as<ExprBinary>(written) : nullptr;
        if (!sum || !holds(sum->right)) return Expr{};
        ExprBinary copy = *sum;
        copy.right = value;
        return make(arena, copy);
    };
    auto with = [&](auto copy) -> std::optional<Stmt> {
        copy.value = assigned(copy.value, copy.compoundOp.has_value());
        return copy.value ? std::optional<Stmt>(make(arena, copy)) : std::nullopt;
    };
    if (const StmtAssignment* s = as<StmtAssignment>(stmt)) return with(*s);
    if (const StmtMemberAssign* s = as<StmtMemberAssign>(stmt)) return with(*s);
    if (const StmtIndexAssign* s = as<StmtIndexAssign>(stmt)) return with(*s);
    return std::nullopt;
}

}  // namespace azora
