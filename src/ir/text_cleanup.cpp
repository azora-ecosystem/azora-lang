#include "ir/text_cleanup.h"

#include "base/ordered.h"
#include "ir/ir_optimizer.h"
#include "ir/mangling.h"

#include <optional>
#include <vector>

namespace azora {
namespace TextCleanup {

namespace {

using Stmts = std::vector<IrStmt>;

/** A value held in a register: nothing it was read from stays reachable through it. */
bool scalar(const IrType& type) {
    return irIs<IrTypeInteger>(type) || irIs<IrTypeBool>(type) || irIs<IrTypeChar>(type) || irIs<IrTypeFloat>(type) || irIs<IrTypeDouble>(type);
}

bool isText(const IrExpr& expr) { return irIs<IrTypeString>(typeOf(expr)); }

/** A local's declaration, whichever keyword wrote it. */
struct Local {
    std::string name;
    IrType type;
    IrExpr initializer;
    /** Evaluated later or more than once: lazy and reactive locals. */
    bool deferred = false;
};

std::optional<Local> localOf(const IrStmt& stmt) {
    if (const IrStmtVarDecl* d = as<IrStmtVarDecl>(stmt)) return Local{d->name, d->type, d->initializer, d->lazy || d->reactiveLifetime};
    if (const IrStmtFinDecl* d = as<IrStmtFinDecl>(stmt)) return Local{d->name, d->type, d->initializer, d->lazy || d->reactiveLifetime};
    if (const IrStmtLetDecl* d = as<IrStmtLetDecl>(stmt)) return Local{d->name, d->type, d->initializer, d->lazy || d->reactiveLifetime};
    return std::nullopt;
}

struct Pass {
    Arena& arena;
    OrderedMap<std::string, const IrFunction*> functions;
    /** Names more than one function has: a call there does not say which. */
    OrderedSet<std::string> shared;
    /** Function -> its `String` parameters it only reads: an argument is the caller's again once the call returns. */
    OrderedMap<std::string, OrderedSet<int32_t>> lent;
    /** Functions outside the compiler (`bridge .C`), whatever they are named: any may keep its argument. */
    OrderedSet<std::string> foreign;
    int32_t temporary = 0;

    // -- What a piece of code does with a local ------------------------------------------

    /** Whether the call [c] only reads its argument [index]. */
    bool lends(const IrExprCall& c, size_t index) const {
        if (c.receiver) return false;
        for (const IrExpr& a : c.args) {
            if (is<IrExprSpread>(a)) return false;
        }
        if (functions.contains(c.name)) {
            const OrderedSet<int32_t>* read = lent.get(c.name);
            return read && read->contains((int32_t)index);
        }
        if (foreign.contains(c.name)) return false;
        // The builtins that write a string out, or answer a question about one.
        static const char* const reading[] = {"println",  "print",   "stringLength", "charAt",   "ord",
                                              "isDigit",  "isAlpha", "startsWith",   "endsWith", "contains", "indexOf"};
        for (const char* name : reading) {
            if (symbolDenotes(c.name, name)) return true;
        }
        return false;
    }

    /** [onlyRead] for each of [all], every one in the same kind of place. */
    bool allRead(const std::vector<IrExpr>& all, const std::string& name, bool read) const {
        for (const IrExpr& e : all) {
            if (!onlyRead(e, name, read)) return false;
        }
        return true;
    }

    /**
     * Whether [expr] uses [name]'s text only while it is evaluated. [read]: the
     * value of [expr] itself goes no further than the code around it, which
     * looks at it and keeps nothing.
     */
    bool onlyRead(const IrExpr& expr, const std::string& name, bool read) const {
        switch (expr.kind()) {
            case IrExprKind::None:
            case IrExprKind::UnitLiteral:
            case IrExprKind::IntLiteral:
            case IrExprKind::DoubleLiteral:
            case IrExprKind::StringLiteral:
            case IrExprKind::EnumLiteral:
            case IrExprKind::BoolLiteral:
            case IrExprKind::CharLiteral:
                return true;
            case IrExprKind::Var: return read || cast<IrExprVar>(expr).name != name;
            case IrExprKind::StringTemplate: {
                const IrExprStringTemplate& t = cast<IrExprStringTemplate>(expr);
                // Joining copies every part; a part alone may be handed back as it is.
                for (const IrTemplatePart& p : t.parts) {
                    if (!p.isLiteral && !onlyRead(p.expr, name, read || t.parts.size() > 1)) return false;
                }
                return true;
            }
            case IrExprKind::Binary: {
                const IrExprBinary& b = cast<IrExprBinary>(expr);
                // Comparing reads both sides, and joining or repeating copies them.
                bool reads = scalar(b.type) || buildsText(expr);
                return onlyRead(b.left, name, reads) && onlyRead(b.right, name, reads);
            }
            case IrExprKind::Unary: return onlyRead(cast<IrExprUnary>(expr).operand, name, false);
            case IrExprKind::Member: {
                const IrExprMember& m = cast<IrExprMember>(expr);
                return onlyRead(m.target, name, isText(m.target) && scalar(m.type));
            }
            case IrExprKind::Index: {
                const IrExprIndex& i = cast<IrExprIndex>(expr);
                return onlyRead(i.target, name, isText(i.target) && scalar(i.type)) && onlyRead(i.index, name, false);
            }
            case IrExprKind::IfExpr: {
                const IrExprIfExpr& e = cast<IrExprIfExpr>(expr);
                return onlyRead(e.condition, name, false) && onlyRead(e.thenExpr, name, read) && onlyRead(e.elseExpr, name, read);
            }
            case IrExprKind::Call: {
                const IrExprCall& c = cast<IrExprCall>(expr);
                for (size_t i = 0; i < c.args.size(); i++) {
                    if (!onlyRead(c.args[i], name, lends(c, i))) return false;
                }
                return onlyRead(c.receiver, name, false);
            }
            case IrExprKind::MethodCall: {
                const IrExprMethodCall& m = cast<IrExprMethodCall>(expr);
                return onlyRead(m.target, name, false) && allRead(m.args, name, false);
            }
            case IrExprKind::StructCtor: return allRead(cast<IrExprStructCtor>(expr).args, name, false);
            case IrExprKind::ArrayLiteral: return allRead(cast<IrExprArrayLiteral>(expr).elements, name, false);
            case IrExprKind::TupleLit: return allRead(cast<IrExprTupleLit>(expr).elements, name, false);
            case IrExprKind::NumCast: return onlyRead(cast<IrExprNumCast>(expr).value, name, false);
            default:
                // Captured, or used in some way not listed here: only where it is not named at all.
                return !mentions(IrStmt(make(arena, IrStmtExprStmt{expr})), name);
        }
    }

    static bool mentions(const IrStmt& stmt, const std::string& name) { return IrOptimizer().referencedNames({stmt}).contains(name); }

    /** [onlyRead] for a block that may be missing. */
    bool onlyRead(const std::optional<Stmts>& stmts, const std::string& name) const { return !stmts || onlyRead(*stmts, name); }

    /** Whether [stmts] use [name]'s text only while they run, never give the name another value, and declare no other [name]. */
    bool onlyRead(const Stmts& stmts, const std::string& name) const {
        for (const IrStmt& stmt : stmts) {
            if (!onlyRead(stmt, name)) return false;
        }
        return true;
    }

    bool onlyRead(const IrStmt& stmt, const std::string& name) const {
        if (std::optional<Local> local = localOf(stmt)) {
            if (local->name == name) return false;
            return local->deferred ? !mentions(stmt, name) : onlyRead(local->initializer, name, false);
        }
        switch (stmt.kind()) {
            case IrStmtKind::None:
            case IrStmtKind::Break:
            case IrStmtKind::Continue:
                return true;
            case IrStmtKind::Assignment: {
                const IrStmtAssignment& s = cast<IrStmtAssignment>(stmt);
                return s.name != name && onlyRead(s.value, name, false);
            }
            case IrStmtKind::MemberAssign: {
                const IrStmtMemberAssign& s = cast<IrStmtMemberAssign>(stmt);
                return onlyRead(s.target, name, false) && onlyRead(s.value, name, false);
            }
            case IrStmtKind::IndexAssign: {
                const IrStmtIndexAssign& s = cast<IrStmtIndexAssign>(stmt);
                return onlyRead(s.target, name, false) && onlyRead(s.index, name, false) && onlyRead(s.value, name, false);
            }
            case IrStmtKind::Return: return onlyRead(cast<IrStmtReturn>(stmt).value, name, false);
            case IrStmtKind::ExprStmt: return onlyRead(cast<IrStmtExprStmt>(stmt).expr, name, false);
            case IrStmtKind::Throw: return onlyRead(cast<IrStmtThrow>(stmt).value, name, false);
            case IrStmtKind::Assert: {
                const IrStmtAssert& s = cast<IrStmtAssert>(stmt);
                return onlyRead(s.condition, name, false) && onlyRead(s.message, name, true);
            }
            case IrStmtKind::Scope: return onlyRead(cast<IrStmtScope>(stmt).body, name);
            case IrStmtKind::If: {
                const IrStmtIf& s = cast<IrStmtIf>(stmt);
                return onlyRead(s.condition, name, false) && onlyRead(s.thenBranch, name) && onlyRead(s.elseBranch, name);
            }
            case IrStmtKind::While: {
                const IrStmtWhile& s = cast<IrStmtWhile>(stmt);
                return onlyRead(s.condition, name, false) && onlyRead(s.body, name);
            }
            case IrStmtKind::Loop: return onlyRead(cast<IrStmtLoop>(stmt).body, name);
            case IrStmtKind::For: {
                const IrStmtFor& s = cast<IrStmtFor>(stmt);
                return s.counter != name && s.indexName != name && onlyRead(s.start, name, false) && onlyRead(s.end, name, false) &&
                       onlyRead(s.step, name, false) && onlyRead(s.body, name);
            }
            case IrStmtKind::ForEach: {
                const IrStmtForEach& s = cast<IrStmtForEach>(stmt);
                return s.elem != name && s.indexName != name && onlyRead(s.iterable, name, false) && onlyRead(s.body, name);
            }
            case IrStmtKind::When: {
                const IrStmtWhen& s = cast<IrStmtWhen>(stmt);
                if (!onlyRead(s.scrutinee, name, isText(s.scrutinee)) || !onlyRead(s.elseBranch, name)) return false;
                for (const IrWhenBranch& b : s.branches) {
                    for (const IrExpr& p : b.patterns) {
                        const IrExprSlotPattern* slot = as<IrExprSlotPattern>(p);
                        if (!slot && !onlyRead(p, name, isText(p))) return false;
                        if (!slot) continue;
                        for (const std::string& bound : slot->bindings) {
                            if (bound == name) return false;
                        }
                    }
                    if (!onlyRead(b.body, name)) return false;
                }
                return true;
            }
            case IrStmtKind::Try: {
                const IrStmtTry& s = cast<IrStmtTry>(stmt);
                return s.catchName != name && onlyRead(s.body, name) && onlyRead(s.catchBody, name);
            }
            // A generator's locals outlive the statements around a `yield`.
            case IrStmtKind::Yield: return false;
            // A deferred or reactive body runs later than where it stands.
            default: return !mentions(stmt, name);
        }
    }

    /** The parameters every function only reads: all that could be, less each found to be kept until none is. */
    void findLentParameters() {
        for (const auto& [name, f] : functions) {
            // A task may still run when its call has returned, and a body elsewhere is not known.
            if (f->isTask || f->isReactive || f->isPrecompiled || f->body.empty() || shared.contains(name)) continue;
            OrderedSet<int32_t> read;
            for (size_t i = 0; i < f->params.size(); i++) {
                bool variadic = f->variadicParam && *f->variadicParam == (int32_t)i;
                if (!variadic && irIs<IrTypeString>(f->params[i].second)) read.add((int32_t)i);
            }
            if (!read.empty()) lent.set(name, read);
        }
        for (bool changed = true; changed;) {
            changed = false;
            for (const auto& [name, f] : functions) {
                const OrderedSet<int32_t>* found = lent.get(name);
                if (!found) continue;
                OrderedSet<int32_t> read;
                for (int32_t i : *found) {
                    if (onlyRead(f->body, f->params[(size_t)i].first)) read.add(i);
                }
                if (read.size() == found->size()) continue;
                changed = true;
                lent.set(name, read);
            }
        }
    }

    // -- Freeing ---------------------------------------------------------------------------

    IrStmt freeing(const std::string& name) {
        IrExpr local = make(arena, IrExprVar{name, IrTypes::string()});
        return make(arena, IrStmtExprStmt{make(arena, IrExprCall{FREE_TEXT, {local}, IrTypes::unit(), {}})});
    }

    /** The loops entered since the local's block began: what a `break` or `continue` there may stop at. */
    using Loops = std::vector<std::optional<std::string>>;

    static bool leaves(const std::optional<std::string>& label, const Loops& loops) {
        if (!label) return loops.empty();
        for (const std::optional<std::string>& l : loops) {
            if (l == label) return false;
        }
        return true;
    }

    /** [stmts], within the block of [name], freeing its text before each way out of that block. */
    Stmts freedAtExits(const Stmts& stmts, const std::string& name, const Loops& loops) {
        Stmts out;
        auto inLoop = [&](const Stmts& body, const std::optional<std::string>& label) {
            Loops inner = loops;
            inner.push_back(label);
            return freedAtExits(body, name, inner);
        };
        auto optional = [&](const std::optional<Stmts>& body) -> std::optional<Stmts> {
            if (!body) return std::nullopt;
            return freedAtExits(*body, name, loops);
        };
        for (const IrStmt& stmt : stmts) {
            switch (stmt.kind()) {
                case IrStmtKind::Return: {
                    const IrStmtReturn& s = cast<IrStmtReturn>(stmt);
                    if (!s.value || !mentions(stmt, name)) {
                        out.push_back(freeing(name));
                        out.push_back(stmt);
                        break;
                    }
                    // The result is worked out from the text before it goes.
                    std::string result = "__text_return_" + std::to_string(temporary++);
                    IrType type = typeOf(s.value);
                    out.push_back(make(arena, IrStmtFinDecl{result, type, s.value}));
                    out.push_back(freeing(name));
                    out.push_back(make(arena, IrStmtReturn{make(arena, IrExprVar{result, type})}));
                    break;
                }
                case IrStmtKind::Break:
                    if (leaves(cast<IrStmtBreak>(stmt).label, loops)) out.push_back(freeing(name));
                    out.push_back(stmt);
                    break;
                case IrStmtKind::Continue:
                    if (leaves(cast<IrStmtContinue>(stmt).label, loops)) out.push_back(freeing(name));
                    out.push_back(stmt);
                    break;
                case IrStmtKind::Scope: {
                    IrStmtScope c = cast<IrStmtScope>(stmt);
                    c.body = freedAtExits(c.body, name, loops);
                    out.push_back(make(arena, std::move(c)));
                    break;
                }
                case IrStmtKind::If: {
                    IrStmtIf c = cast<IrStmtIf>(stmt);
                    c.thenBranch = freedAtExits(c.thenBranch, name, loops);
                    c.elseBranch = optional(c.elseBranch);
                    out.push_back(make(arena, std::move(c)));
                    break;
                }
                case IrStmtKind::While: {
                    IrStmtWhile c = cast<IrStmtWhile>(stmt);
                    c.body = inLoop(c.body, c.label);
                    out.push_back(make(arena, std::move(c)));
                    break;
                }
                case IrStmtKind::For: {
                    IrStmtFor c = cast<IrStmtFor>(stmt);
                    c.body = inLoop(c.body, c.label);
                    out.push_back(make(arena, std::move(c)));
                    break;
                }
                case IrStmtKind::ForEach: {
                    IrStmtForEach c = cast<IrStmtForEach>(stmt);
                    c.body = inLoop(c.body, c.label);
                    out.push_back(make(arena, std::move(c)));
                    break;
                }
                case IrStmtKind::Loop: {
                    IrStmtLoop c = cast<IrStmtLoop>(stmt);
                    c.body = inLoop(c.body, c.label);
                    out.push_back(make(arena, std::move(c)));
                    break;
                }
                case IrStmtKind::When: {
                    IrStmtWhen c = cast<IrStmtWhen>(stmt);
                    for (IrWhenBranch& b : c.branches) b.body = freedAtExits(b.body, name, loops);
                    c.elseBranch = optional(c.elseBranch);
                    out.push_back(make(arena, std::move(c)));
                    break;
                }
                case IrStmtKind::Try: {
                    IrStmtTry c = cast<IrStmtTry>(stmt);
                    c.body = freedAtExits(c.body, name, loops);
                    c.catchBody = optional(c.catchBody);
                    out.push_back(make(arena, std::move(c)));
                    break;
                }
                default: out.push_back(stmt); break;
            }
        }
        return out;
    }

    static bool endsElsewhere(const Stmts& stmts) {
        if (stmts.empty()) return false;
        IrStmtKind last = stmts.back().kind();
        return last == IrStmtKind::Return || last == IrStmtKind::Break || last == IrStmtKind::Continue || last == IrStmtKind::Throw;
    }

    std::optional<Stmts> lowerOptional(const std::optional<Stmts>& stmts) {
        if (!stmts) return std::nullopt;
        return lower(*stmts);
    }

    /** The blocks [stmt] holds, lowered. */
    IrStmt lowerInside(const IrStmt& stmt) {
        switch (stmt.kind()) {
            case IrStmtKind::Scope: {
                IrStmtScope c = cast<IrStmtScope>(stmt);
                c.body = lower(c.body);
                return make(arena, std::move(c));
            }
            case IrStmtKind::If: {
                IrStmtIf c = cast<IrStmtIf>(stmt);
                c.thenBranch = lower(c.thenBranch);
                c.elseBranch = lowerOptional(c.elseBranch);
                return make(arena, std::move(c));
            }
            case IrStmtKind::While: {
                IrStmtWhile c = cast<IrStmtWhile>(stmt);
                c.body = lower(c.body);
                return make(arena, std::move(c));
            }
            case IrStmtKind::For: {
                IrStmtFor c = cast<IrStmtFor>(stmt);
                c.body = lower(c.body);
                return make(arena, std::move(c));
            }
            case IrStmtKind::ForEach: {
                IrStmtForEach c = cast<IrStmtForEach>(stmt);
                c.body = lower(c.body);
                return make(arena, std::move(c));
            }
            case IrStmtKind::Loop: {
                IrStmtLoop c = cast<IrStmtLoop>(stmt);
                c.body = lower(c.body);
                return make(arena, std::move(c));
            }
            case IrStmtKind::When: {
                IrStmtWhen c = cast<IrStmtWhen>(stmt);
                for (IrWhenBranch& b : c.branches) b.body = lower(b.body);
                c.elseBranch = lowerOptional(c.elseBranch);
                return make(arena, std::move(c));
            }
            case IrStmtKind::Try: {
                IrStmtTry c = cast<IrStmtTry>(stmt);
                c.body = lower(c.body);
                c.catchBody = lowerOptional(c.catchBody);
                return make(arena, std::move(c));
            }
            default: return stmt;
        }
    }

    /** A block: last local first, so that each one's exits include those written for the locals after it. */
    Stmts lower(const Stmts& stmts) {
        Stmts rest;
        for (size_t at = stmts.size(); at-- > 0;) {
            std::optional<Local> local = localOf(stmts[at]);
            if (local && !local->deferred && irIs<IrTypeString>(local->type) && buildsText(local->initializer) &&
                onlyRead(Stmts(stmts.begin() + (std::ptrdiff_t)at + 1, stmts.end()), local->name)) {
                rest = freedAtExits(rest, local->name, {});
                if (!endsElsewhere(rest)) rest.push_back(freeing(local->name));
            }
            rest.insert(rest.begin(), lowerInside(stmts[at]));
        }
        return rest;
    }
};

}  // namespace

bool buildsText(const IrExpr& expr) {
    if (const IrExprStringTemplate* t = as<IrExprStringTemplate>(expr)) {
        if (t->parts.size() != 1) return t->parts.size() > 1;
        // Alone, a number or a character is converted; a string may be handed back as it is.
        const IrTemplatePart& only = t->parts[0];
        return !only.isLiteral && scalar(typeOf(only.expr)) && !irIs<IrTypeBool>(typeOf(only.expr));
    }
    if (const IrExprCall* c = as<IrExprCall>(expr)) return !c->receiver && c->name == Intrinsics::SIMD_TEXT;
    const IrExprBinary* b = as<IrExprBinary>(expr);
    if (!b || !irIs<IrTypeString>(b->type)) return false;
    IrType left = typeOf(b->left);
    IrType right = typeOf(b->right);
    if (irIs<IrTypeAny>(left) || irIs<IrTypeAny>(right)) return false;
    if (b->op == IrBinaryOp::ADD) return irIs<IrTypeString>(left) || irIs<IrTypeString>(right);
    return b->op == IrBinaryOp::MUL && ((irIs<IrTypeString>(left) && irEquals(right, IrTypes::intType())) ||
                                        (irEquals(left, IrTypes::intType()) && irIs<IrTypeString>(right)));
}

IrProgram lower(Arena& arena, const IrProgram& program) {
    Pass pass{arena, {}, {}, {}, {}, 0};
    for (const IrTopLevel& item : program.items) {
        if (const IrTopLevelExtern* e = as<IrTopLevelExtern>(item); e && e->foreign) pass.foreign.add(e->name);
    }
    for (const IrFunction* f : program.functions()) {
        if (pass.functions.contains(f->name)) pass.shared.add(f->name);
        pass.functions.set(f->name, f);
    }
    pass.findLentParameters();
    IrProgram out = program;
    for (IrTopLevel& item : out.items) {
        if (const IrTopLevelFunc* f = as<IrTopLevelFunc>(item)) {
            if (f->function.isReactive || f->function.body.empty()) continue;
            IrTopLevelFunc c = *f;
            c.function.body = pass.lower(c.function.body);
            item = make(arena, std::move(c));
        } else if (const IrTopLevelTest* t = as<IrTopLevelTest>(item)) {
            IrTopLevelTest c = *t;
            c.body = pass.lower(c.body);
            item = make(arena, std::move(c));
        }
    }
    return out;
}

}  // namespace TextCleanup
}  // namespace azora
