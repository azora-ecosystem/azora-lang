#include "ir/text_cleanup.h"

#include "base/failure.h"
#include "ir/ir_optimizer.h"
#include "ir/ir_rewriter.h"
#include "ir/mangling.h"

#include <algorithm>
#include <functional>
#include <optional>
#include <utility>
#include <vector>

namespace azora {
namespace TextCleanup {

namespace {

using IrRewriting::Local;
using IrRewriting::localOf;
using IrRewriting::Rewriter;
using IrRewriting::Stmts;

/** A value held in a register: nothing it was read from stays reachable through it. */
bool scalar(const IrType& type) {
    return irIs<IrTypeInteger>(type) || irIs<IrTypeBool>(type) || irIs<IrTypeChar>(type) || irIs<IrTypeFloat>(type) || irIs<IrTypeDouble>(type);
}

/** A `String`, or a `String?`: the address of a text, or none. */
bool isText(const IrType& type) {
    const IrTypeNullable* optional = irAs<IrTypeNullable>(type);
    return irIs<IrTypeString>(optional ? optional->inner : type);
}

bool isText(const IrExpr& expr) { return isText(typeOf(expr)); }

/** A type parameter's value, or one that may be missing. */
bool isErased(const IrType& type) {
    const IrTypeNullable* optional = irAs<IrTypeNullable>(type);
    return irIs<IrTypeAny>(optional ? optional->inner : type);
}

bool isNull(const IrExpr& expr) {
    const IrExprVar* v = as<IrExprVar>(expr);
    return v && v->name == "__null";
}

/** The one part of a template of nothing but a text, `"${name}"`; null for any other expression. */
const IrExpr* textAlone(const IrExpr& expr) {
    const IrExprStringTemplate* t = as<IrExprStringTemplate>(expr);
    return t && t->parts.size() == 1 && !t->parts[0].isLiteral && irIs<IrTypeString>(typeOf(t->parts[0].expr)) ? &t->parts[0].expr : nullptr;
}

/** The two texts [expr] is one of: an `if`'s, `a ?? b`'s, `a catch b`'s; none for any other expression. */
std::optional<std::pair<IrExpr, IrExpr>> choice(const IrExpr& expr) {
    std::optional<std::pair<IrExpr, IrExpr>> of;
    if (const IrExprIfExpr* e = as<IrExprIfExpr>(expr)) of.emplace(e->thenExpr, e->elseExpr);
    if (const IrExprCatchExpr* e = as<IrExprCatchExpr>(expr)) of.emplace(e->expr, e->fallback);
    const IrExprCall* c = as<IrExprCall>(expr);
    if (c && c->name == Intrinsics::NULL_COALESCE && c->args.size() == 2) of.emplace(c->args[0], c->args[1]);
    auto text = [](const IrExpr& side) { return isText(side) || isNull(side) || irIs<IrTypeNothing>(typeOf(side)); };
    return of && isText(expr) && text(of->first) && text(of->second) ? of : std::nullopt;
}

/** What is known of the text a call answers with. */
using Answers = std::function<IrAnsweredText(const IrExpr&)>;

/** As this pass marked the call. */
IrAnsweredText marked(const IrExpr& call) {
    if (const IrExprCall* c = as<IrExprCall>(call)) return c->text;
    const IrExprMethodCall* m = as<IrExprMethodCall>(call);
    return m ? m->text : IrAnsweredText::HELD;
}

/** Whether [expr] is text built there and then, on some path at least. */
bool builds(const IrExpr& expr, const Answers& answers) {
    if (buildsText(expr) || textAlone(expr)) return true;
    if (std::optional<std::pair<IrExpr, IrExpr>> of = choice(expr)) return builds(of->first, answers) || builds(of->second, answers);
    if (const IrExprNumCast* seen = as<IrExprNumCast>(expr)) return isText(seen->type) && isText(seen->value) && builds(seen->value, answers);
    if (is<IrExprCall>(expr) || is<IrExprMethodCall>(expr)) return isText(expr) && answers(expr) == IrAnsweredText::LOOSE;
    return false;
}

/** Whether [expr] is text no one else holds on any path: built there and then, or a constant, or none. */
bool loose(const IrExpr& expr, const Answers& answers) {
    if (is<IrExprStringLiteral>(expr) || isNull(expr) || irIs<IrTypeNothing>(typeOf(expr)) || buildsText(expr)) return true;
    if (std::optional<std::pair<IrExpr, IrExpr>> of = choice(expr)) return loose(of->first, answers) && loose(of->second, answers);
    if (const IrExprNumCast* seen = as<IrExprNumCast>(expr)) return isText(seen->type) && loose(seen->value, answers);
    if (is<IrExprCall>(expr) || is<IrExprMethodCall>(expr)) return isText(expr) && answers(expr) != IrAnsweredText::HELD;
    return false;
}

/** The blocks [stmt] holds, each through [change]. */
IrStmt inside(Arena& arena, const IrStmt& stmt, const std::function<Stmts(const Stmts&)>& change) {
    auto optional = [&](std::optional<Stmts>& body) {
        if (body) body = change(*body);
    };
    auto body = [&](auto c) {
        c.body = change(c.body);
        return IrStmt(make(arena, std::move(c)));
    };
    switch (stmt.kind()) {
        case IrStmtKind::Scope: return body(cast<IrStmtScope>(stmt));
        case IrStmtKind::While: return body(cast<IrStmtWhile>(stmt));
        case IrStmtKind::For: return body(cast<IrStmtFor>(stmt));
        case IrStmtKind::ForEach: return body(cast<IrStmtForEach>(stmt));
        case IrStmtKind::Loop: return body(cast<IrStmtLoop>(stmt));
        case IrStmtKind::If: {
            IrStmtIf c = cast<IrStmtIf>(stmt);
            c.thenBranch = change(c.thenBranch);
            optional(c.elseBranch);
            return make(arena, std::move(c));
        }
        case IrStmtKind::When: {
            IrStmtWhen c = cast<IrStmtWhen>(stmt);
            for (IrWhenBranch& b : c.branches) b.body = change(b.body);
            optional(c.elseBranch);
            return make(arena, std::move(c));
        }
        case IrStmtKind::Try: {
            IrStmtTry c = cast<IrStmtTry>(stmt);
            c.body = change(c.body);
            optional(c.catchBody);
            return make(arena, std::move(c));
        }
        default: return stmt;
    }
}

/** Runs [visit] on each block [stmt] holds. */
void eachBlock(const IrStmt& stmt, const std::function<void(const Stmts&)>& visit) {
    switch (stmt.kind()) {
        case IrStmtKind::Scope: return visit(cast<IrStmtScope>(stmt).body);
        case IrStmtKind::While: return visit(cast<IrStmtWhile>(stmt).body);
        case IrStmtKind::For: return visit(cast<IrStmtFor>(stmt).body);
        case IrStmtKind::ForEach: return visit(cast<IrStmtForEach>(stmt).body);
        case IrStmtKind::Loop: return visit(cast<IrStmtLoop>(stmt).body);
        case IrStmtKind::If: {
            const IrStmtIf& s = cast<IrStmtIf>(stmt);
            visit(s.thenBranch);
            if (s.elseBranch) visit(*s.elseBranch);
            return;
        }
        case IrStmtKind::When: {
            const IrStmtWhen& s = cast<IrStmtWhen>(stmt);
            for (const IrWhenBranch& b : s.branches) visit(b.body);
            if (s.elseBranch) visit(*s.elseBranch);
            return;
        }
        case IrStmtKind::Try: {
            const IrStmtTry& s = cast<IrStmtTry>(stmt);
            visit(s.body);
            if (s.catchBody) visit(*s.catchBody);
            return;
        }
        default: return;
    }
}

/** Whether [stmts], from [from] on, give [name] another value. */
bool assigns(const Stmts& stmts, size_t from, const std::string& name) {
    for (size_t i = from; i < stmts.size(); i++) {
        const IrStmtAssignment* s = as<IrStmtAssignment>(stmts[i]);
        if (s && s->name == name) return true;
        bool found = false;
        eachBlock(stmts[i], [&](const Stmts& body) { found = found || assigns(body, 0, name); });
        if (found) return true;
    }
    return false;
}

bool mentions(const IrStmt& stmt, const OrderedSet<std::string>& names) {
    OrderedSet<std::string> found = IrOptimizer().referencedNames({stmt});
    return std::any_of(names.begin(), names.end(), [&](const std::string& name) { return found.contains(name); });
}

/** The variable a text is read from as it is: `s`, and `s` seen as the text an optional holds. */
const IrExprVar* variable(const IrExpr& expr) {
    if (const IrExprNumCast* seen = as<IrExprNumCast>(expr)) return isText(seen->type) && isText(seen->value) ? variable(seen->value) : nullptr;
    return as<IrExprVar>(expr);
}

struct Pass {
    Arena& arena;
    const Facts& given;
    /** More implementers of the specs may come. */
    bool open = false;
    OrderedMap<std::string, const IrFunction*> functions;
    /** Names more than one function has: a call there does not say which. */
    OrderedSet<std::string> shared;
    OrderedMap<std::string, const IrSpecTable*> specs;
    /**
     * Functions outside the compiler (`bridge .C`), whatever they are named, and
     * whether each answers with a `String`: a copy the call makes. Any of them
     * may keep its argument.
     */
    OrderedMap<std::string, bool> foreign;
    /** Function -> its parameters holding text it only reads: an argument is the caller's again once the call returns. */
    OrderedMap<std::string, OrderedSet<int32_t>> reads;
    /** The functions whose every result is built for the caller or a constant, and those of them that build any. */
    OrderedSet<std::string> gives;
    OrderedSet<std::string> makes;
    /** While [reads] is being worked out: the function looked at, and who relies on what a function was taken to read. */
    const std::string* looking = nullptr;
    OrderedMap<std::string, OrderedSet<std::string>> relying;
    int32_t temporary = 0;

    // -- What calls do --------------------------------------------------------------------

    /** The functions that implement member [name] of [target]'s spec; none when they are not all known. */
    std::vector<std::string> implementers(const IrExpr& target, const std::string& name) const {
        std::vector<std::string> out;
        IrType type = typeOf(target);
        const IrTypeNamed* named = irAs<IrTypeNamed>(type);
        const IrSpecTable* const* table = named && !open ? specs.get(named->name) : nullptr;
        if (!table) return out;
        for (const IrSpecImpl& impl : (*table)->impls) {
            const std::string* function = impl.methodFuncs.get(name);
            if (!function || !functions.contains(*function)) return {};
            out.push_back(*function);
        }
        return out;
    }

    /** Whether function [name] only reads the text its parameter [index] holds. */
    bool readsOnly(const std::string& name, int32_t index) {
        const OrderedSet<int32_t>* read = reads.get(name);
        if (!read || !read->contains(index)) return false;
        if (looking) relying.getOrPut(name, {}).add(*looking);
        return true;
    }

    /** Whether the call [c] is of the compiler's own [local]. */
    bool builtin(const IrExprCall& c, const char* local) const {
        return !c.receiver && !functions.contains(c.name) && !foreign.contains(c.name) && symbolDenotes(c.name, local);
    }

    /** Whether the call [c] writes its argument out, freeing one built for that itself. */
    bool prints(const IrExprCall& c) const { return builtin(c, Intrinsics::PRINTLN) || builtin(c, Intrinsics::PRINT); }

    static bool spreads(const std::vector<IrExpr>& args) {
        return std::any_of(args.begin(), args.end(), [](const IrExpr& a) { return is<IrExprSpread>(a); });
    }

    /** Whether the call [c] only reads the text of its argument [index]. */
    bool lends(const IrExprCall& c, size_t index) {
        if (c.receiver || spreads(c.args)) return false;
        // The compiler's dispatchers over a type parameter's type compare and hash a text's characters.
        for (const char* name : {"__witness_same", "__witness_equal", "__witness_hash"}) {
            if (c.name == name) return true;
        }
        if (functions.contains(c.name)) return readsOnly(c.name, (int32_t)index);
        if (c.name == COPY_TEXT || c.name == FREE_TEXT) return true;
        // The builtins that write a string out, answer a question about one or make something else of it.
        static const char* const reading[] = {"println",  "print",   "stringLength", "charAt",   "ord",     "isDigit",  "isAlpha",
                                              "startsWith", "endsWith", "contains",   "indexOf", "toChars", "substring",
                                              "envVar",   "hasEnvVar", "_fsExists",   "_fsRead", "_fsWrite", "_commandParts"};
        return std::any_of(std::begin(reading), std::end(reading), [&](const char* name) { return builtin(c, name); });
    }

    bool lends(const IrExprMethodCall& m, size_t index) {
        std::vector<std::string> known = spreads(m.args) ? std::vector<std::string>{} : implementers(m.target, m.name);
        // An implementer's function takes the pack before the member's own arguments.
        return !known.empty() && std::all_of(known.begin(), known.end(), [&](const std::string& f) { return readsOnly(f, (int32_t)index + 1); });
    }

    /** Whether the member [m] calls may write to its argument [index]'s place. */
    bool writes(const IrExprMethodCall& m, size_t index) const {
        IrType type = typeOf(m.target);
        const IrTypeNamed* named = irAs<IrTypeNamed>(type);
        const IrSpecTable* const* table = named ? specs.get(named->name) : nullptr;
        if (!table) return false;
        return std::any_of((*table)->methods.begin(), (*table)->methods.end(), [&](const IrSpecMethod& method) {
            return method.name == m.name && method.placeParams.contains((int32_t)index);
        });
    }

    /** The text a call answers with, by what is known so far of the functions. */
    IrAnsweredText answer(const IrExpr& call) const {
        auto of = [this](const std::string& name) {
            if (makes.contains(name)) return IrAnsweredText::LOOSE;
            return gives.contains(name) ? IrAnsweredText::CONSTANT : IrAnsweredText::HELD;
        };
        if (const IrExprMethodCall* m = as<IrExprMethodCall>(call)) {
            IrAnsweredText all = IrAnsweredText::HELD;
            for (const std::string& name : implementers(m->target, m->name)) {
                IrAnsweredText one = of(name);
                if (one == IrAnsweredText::HELD) return one;
                all = std::max(all, one);
            }
            return all;
        }
        const IrExprCall& c = cast<IrExprCall>(call);
        if (c.name == COPY_TEXT) return IrAnsweredText::LOOSE;
        if (c.receiver) return IrAnsweredText::HELD;
        if (functions.contains(c.name)) return of(c.name);
        if (const bool* text = foreign.get(c.name)) return *text ? IrAnsweredText::LOOSE : IrAnsweredText::HELD;
        // What the system is asked is copied for whoever asks.
        for (const char* name : {"substring", "fromChars", "envVar", "_fsRead", "_commandParts"}) {
            if (builtin(c, name)) return IrAnsweredText::LOOSE;
        }
        // `toString(5)` writes the number; a text is answered as it is.
        if (builtin(c, Intrinsics::TO_STRING) && c.args.size() == 1) {
            IrType type = typeOf(c.args[0]);
            if (scalar(type) && !irIs<IrTypeBool>(type)) return IrAnsweredText::LOOSE;
        }
        return IrAnsweredText::HELD;
    }

    // -- What a piece of code does with a text ------------------------------------------------

    /** How some code uses the text one name holds. */
    struct Use {
        Pass& pass;
        /** The name, and each other name for the same text met on the way. */
        OrderedSet<std::string> names;
        /**
         * The name is given other text along the way. A place that keeps what it
         * held is then no reason to refuse: it is listed, to be given a copy.
         */
        bool replaced = false;
        /** The function's results are its caller's: a `return` of the name gives the text away. */
        bool givesBack = false;
        std::vector<const IrExprVar*> kept = {};
        std::vector<IrExpr> values = {};
        bool returned = false;

        bool all(const std::vector<IrExpr>& exprs, bool read) {
            return std::all_of(exprs.begin(), exprs.end(), [&](const IrExpr& e) { return reads(e, read); });
        }

        /** Whether [expr], the place an argument stands for, is not the name: what is written there would be the name's own text. */
        bool elsewhere(const IrExpr& expr) {
            const IrExprVar* v = variable(expr);
            return !(v && names.contains(v->name)) && reads(expr, false);
        }

        /**
         * Whether [expr] uses the text only while it is evaluated. [read]: the
         * value of [expr] itself goes no further than the code around it, which
         * looks at it and keeps nothing.
         */
        bool reads(const IrExpr& expr, bool read) {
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
                case IrExprKind::Var: {
                    const IrExprVar& v = cast<IrExprVar>(expr);
                    if (read || !names.contains(v.name)) return true;
                    if (replaced) kept.push_back(&v);
                    return replaced;
                }
                case IrExprKind::StringTemplate: {
                    const IrExprStringTemplate& t = cast<IrExprStringTemplate>(expr);
                    // Joining copies every part; a part alone may be handed back as it is.
                    return std::all_of(t.parts.begin(), t.parts.end(), [&](const IrTemplatePart& p) {
                        return p.isLiteral || reads(p.expr, read || t.parts.size() > 1);
                    });
                }
                case IrExprKind::Binary: {
                    const IrExprBinary& b = cast<IrExprBinary>(expr);
                    // Comparing reads both sides, and joining or repeating copies them.
                    bool looks = scalar(b.type) || buildsText(expr);
                    return reads(b.left, looks) && reads(b.right, looks);
                }
                case IrExprKind::Unary: return elsewhere(cast<IrExprUnary>(expr).operand);
                case IrExprKind::Member: {
                    const IrExprMember& m = cast<IrExprMember>(expr);
                    return reads(m.target, isText(m.target) && scalar(m.type));
                }
                case IrExprKind::Index: {
                    const IrExprIndex& i = cast<IrExprIndex>(expr);
                    return reads(i.target, isText(i.target) && scalar(i.type)) && reads(i.index, false);
                }
                case IrExprKind::IfExpr: {
                    const IrExprIfExpr& e = cast<IrExprIfExpr>(expr);
                    return reads(e.condition, false) && reads(e.thenExpr, read) && reads(e.elseExpr, read);
                }
                case IrExprKind::CatchExpr: return reads(cast<IrExprCatchExpr>(expr).expr, read) && reads(cast<IrExprCatchExpr>(expr).fallback, read);
                case IrExprKind::Call: {
                    const IrExprCall& c = cast<IrExprCall>(expr);
                    // The value given, or one of the two.
                    bool through = c.name == Intrinsics::NULL_COALESCE || c.name == LENT_TEXT || c.name == "__temporary" ||
                                   c.name == "__temporaryUnlessReturned" || c.name == "__held" || pass.builtin(c, Intrinsics::TO_STRING);
                    // What another builtin does with its argument, moving it or writing to it, is not known here.
                    const IrFunction* const* callee = pass.functions.get(c.name);
                    bool known = c.receiver || callee || pass.foreign.contains(c.name);
                    const IrTypeFunction* closure = c.receiver ? irAs<IrTypeFunction>(typeOf(c.receiver)) : nullptr;
                    for (size_t i = 0; i < c.args.size(); i++) {
                        bool looks = through ? read : pass.lends(c, i);
                        bool place = !(through || looks || known) || (callee && (*callee)->placeParams.contains((int32_t)i)) ||
                                     (closure && lendsPlace(*closure, (int32_t)i));
                        if (!(place ? elsewhere(c.args[i]) : reads(c.args[i], looks))) return false;
                    }
                    return reads(c.receiver, false);
                }
                case IrExprKind::MethodCall: {
                    const IrExprMethodCall& m = cast<IrExprMethodCall>(expr);
                    for (size_t i = 0; i < m.args.size(); i++) {
                        if (!(pass.writes(m, i) ? elsewhere(m.args[i]) : reads(m.args[i], pass.lends(m, i)))) return false;
                    }
                    return reads(m.target, false);
                }
                case IrExprKind::StructCtor: return all(cast<IrExprStructCtor>(expr).args, false);
                case IrExprKind::ArrayLiteral: return all(cast<IrExprArrayLiteral>(expr).elements, false);
                case IrExprKind::TupleLit: return all(cast<IrExprTupleLit>(expr).elements, false);
                case IrExprKind::TupleAccess: return reads(cast<IrExprTupleAccess>(expr).target, false);
                case IrExprKind::NumCast: {
                    const IrExprNumCast& seen = cast<IrExprNumCast>(expr);
                    return reads(seen.value, read && (isText(seen.type) || isErased(seen.type)));
                }
                default:
                    // Captured, or used in some way not listed here: only where it is not named at all.
                    return unnamed(IrStmt(make(pass.arena, IrStmtExprStmt{expr})));
            }
        }

        bool unnamed(const IrStmt& stmt) const { return !mentions(stmt, names); }

        bool reads(const std::optional<Stmts>& stmts) { return !stmts || reads(*stmts); }

        /** Whether [stmts], from [from] on, use the text only while they run, and declare no other variable of its names. */
        bool reads(const Stmts& stmts, size_t from = 0) {
            for (size_t i = from; i < stmts.size(); i++) {
                if (!reads(stmts[i])) return false;
            }
            return true;
        }

        bool reads(const Local& local, const IrStmt& stmt) {
            if (names.contains(local.name)) return false;
            if (local.deferred) return unnamed(stmt);
            if (reads(local.initializer, false)) return true;
            // Another name for the text, which has no more of a hold on it: it goes with the block that declares it.
            if (replaced || !(isText(local.type) || isErased(local.type)) || !reads(local.initializer, true)) return false;
            names.add(local.name);
            return true;
        }

        bool reads(const IrStmt& stmt) {
            if (std::optional<Local> local = localOf(stmt)) return reads(*local, stmt);
            switch (stmt.kind()) {
                case IrStmtKind::None:
                case IrStmtKind::Break:
                case IrStmtKind::Continue:
                    return true;
                case IrStmtKind::Assignment: {
                    const IrStmtAssignment& s = cast<IrStmtAssignment>(stmt);
                    if (names.contains(s.name)) {
                        if (!replaced) return false;
                        values.push_back(s.value);
                    }
                    return reads(s.value, false);
                }
                case IrStmtKind::MemberAssign: {
                    const IrStmtMemberAssign& s = cast<IrStmtMemberAssign>(stmt);
                    return reads(s.target, false) && reads(s.value, false);
                }
                case IrStmtKind::IndexAssign: {
                    const IrStmtIndexAssign& s = cast<IrStmtIndexAssign>(stmt);
                    return reads(s.target, false) && reads(s.index, false) && reads(s.value, false);
                }
                case IrStmtKind::Return: {
                    const IrExpr& value = cast<IrStmtReturn>(stmt).value;
                    const IrExprVar* whole = givesBack ? variable(value) : nullptr;
                    if (!whole || !names.contains(whole->name)) return reads(value, false);
                    returned = true;
                    return true;
                }
                case IrStmtKind::ExprStmt: return reads(cast<IrStmtExprStmt>(stmt).expr, false);
                case IrStmtKind::Throw: return reads(cast<IrStmtThrow>(stmt).value, false);
                case IrStmtKind::Assert: {
                    const IrStmtAssert& s = cast<IrStmtAssert>(stmt);
                    return reads(s.condition, false) && reads(s.message, true);
                }
                case IrStmtKind::Trace: {
                    const IrStmtTrace& s = cast<IrStmtTrace>(stmt);
                    return reads(s.level, true) && reads(s.message, true) && reads(s.displayLevel, true);
                }
                case IrStmtKind::Scope: return reads(cast<IrStmtScope>(stmt).body);
                case IrStmtKind::If: {
                    const IrStmtIf& s = cast<IrStmtIf>(stmt);
                    return reads(s.condition, false) && reads(s.thenBranch) && reads(s.elseBranch);
                }
                case IrStmtKind::While: {
                    const IrStmtWhile& s = cast<IrStmtWhile>(stmt);
                    return reads(s.condition, false) && reads(s.body);
                }
                case IrStmtKind::Loop: return reads(cast<IrStmtLoop>(stmt).body);
                case IrStmtKind::For: {
                    const IrStmtFor& s = cast<IrStmtFor>(stmt);
                    if (names.contains(s.counter) || (s.indexName && names.contains(*s.indexName))) return false;
                    return reads(s.start, false) && reads(s.end, false) && reads(s.step, false) && reads(s.body);
                }
                case IrStmtKind::ForEach: {
                    const IrStmtForEach& s = cast<IrStmtForEach>(stmt);
                    if (names.contains(s.elem) || (s.indexName && names.contains(*s.indexName))) return false;
                    return reads(s.iterable, false) && reads(s.body);
                }
                case IrStmtKind::When: {
                    const IrStmtWhen& s = cast<IrStmtWhen>(stmt);
                    if (!reads(s.scrutinee, isText(s.scrutinee)) || !reads(s.elseBranch)) return false;
                    for (const IrWhenBranch& b : s.branches) {
                        for (const IrExpr& p : b.patterns) {
                            const IrExprSlotPattern* slot = as<IrExprSlotPattern>(p);
                            if (!slot && !reads(p, isText(p))) return false;
                            if (slot && std::any_of(slot->bindings.begin(), slot->bindings.end(), [&](const std::string& n) { return names.contains(n); })) return false;
                        }
                        if (!reads(b.body)) return false;
                    }
                    return true;
                }
                case IrStmtKind::Try: {
                    const IrStmtTry& s = cast<IrStmtTry>(stmt);
                    return !(s.catchName && names.contains(*s.catchName)) && reads(s.body) && reads(s.catchBody);
                }
                // A generator's locals outlive the statements around a `yield`.
                case IrStmtKind::Yield: return false;
                // A deferred or reactive body runs later than where it stands.
                default: return unnamed(stmt);
            }
        }
    };

    /**
     * How [local], declared at [at] in [stmts], is used when the text built for
     * it is its own to free; none when it holds none, or something else may
     * hold that too. A place that keeps the text gets a copy only where every
     * text the local is given is its own already: one more copy never leaves
     * more behind than there was.
     */
    std::optional<Use> owner(const Local& local, const Stmts& stmts, size_t at, bool givesBack, const Answers& answers) {
        if (local.deferred || !isText(local.type) || !local.initializer) return std::nullopt;
        Use use{*this, {}, assigns(stmts, at + 1, local.name), givesBack};
        if (!use.replaced && !builds(local.initializer, answers)) return std::nullopt;
        use.names.add(local.name);
        if (!use.reads(stmts, at + 1)) return std::nullopt;
        use.values.push_back(local.initializer);
        if (std::none_of(use.values.begin(), use.values.end(), [&](const IrExpr& v) { return builds(v, answers); })) return std::nullopt;
        bool own = std::all_of(use.values.begin(), use.values.end(), [&](const IrExpr& v) { return loose(v, answers); });
        if (!own && (use.returned || !use.kept.empty())) return std::nullopt;
        return use;
    }

    /**
     * For a [local] whose text something keeps in the end: where the first
     * statement that may keep it stands, and the names it has until then. The
     * text is still its own there, so a way out before that one is to free it.
     */
    std::pair<OrderedSet<std::string>, size_t> untilKept(const Local& local, const Stmts& stmts, size_t at, bool givesBack) {
        OrderedSet<std::string> names;
        size_t end = at + 1;
        if (local.deferred || !isText(local.type) || !local.initializer) return {names, end};
        if (!loose(local.initializer, marked) || !builds(local.initializer, marked)) return {names, end};
        names.add(local.name);
        for (; end < stmts.size(); end++) {
            Use use{*this, names, false, givesBack};
            if (!use.reads(stmts[end])) break;
            names = use.names;
        }
        return {names, end};
    }

    // -- What every function does --------------------------------------------------------------

    /** The parameters every function only reads: all that could be, less each found to be kept until none is. */
    void findReads() {
        std::vector<std::string> left;
        for (const auto& [name, f] : functions) {
            if (shared.contains(name)) continue;
            if (f->isPrecompiled) {
                if (const OrderedSet<int32_t>* known = given.reads.get(name)) reads.set(name, *known);
                continue;
            }
            // A task may still run when its call has returned, and a body elsewhere is not known.
            if (f->isTask || f->isReactive || f->body.empty()) continue;
            OrderedSet<int32_t> read;
            for (size_t i = 0; i < f->params.size(); i++) {
                bool variadic = f->variadicParam && *f->variadicParam == (int32_t)i;
                if (!variadic && (isText(f->params[i].second) || isErased(f->params[i].second))) read.add((int32_t)i);
            }
            if (read.empty()) continue;
            reads.set(name, read);
            left.push_back(name);
        }
        while (!left.empty()) {
            std::string name = left.back();
            left.pop_back();
            const OrderedSet<int32_t> before = *reads.get(name);
            const IrFunction* f = *functions.get(name);
            looking = &name;
            OrderedSet<int32_t> read;
            for (int32_t i : before) {
                Use use{*this, {}};
                use.names.add(f->params[(size_t)i].first);
                if (use.reads(f->body)) read.add(i);
            }
            looking = nullptr;
            if (read.size() == before.size()) continue;
            reads.set(name, read);
            if (const OrderedSet<std::string>* rely = relying.get(name)) {
                for (const std::string& other : *rely) {
                    if (other != name && std::find(left.begin(), left.end(), other) == left.end()) left.push_back(other);
                }
                if (rely->contains(name)) left.push_back(name);
            }
        }
    }

    /** A text local in scope at a `return`: its declaration, at [at] of [block]. */
    struct Declared {
        Local local;
        const Stmts* block;
        size_t at;
    };

    /** Whether [accept] holds for each value [stmts] return, given the text locals in scope there. */
    static bool everyReturn(const Stmts& stmts, std::vector<Declared>& scope, const std::function<bool(const IrExpr&, const std::vector<Declared>&)>& accept) {
        size_t outer = scope.size();
        bool holds = true;
        for (size_t i = 0; i < stmts.size() && holds; i++) {
            if (std::optional<Local> local = localOf(stmts[i]); local && isText(local->type)) scope.push_back(Declared{*local, &stmts, i});
            if (const IrStmtReturn* r = as<IrStmtReturn>(stmts[i])) holds = accept(r->value, scope);
            eachBlock(stmts[i], [&](const Stmts& body) { holds = holds && everyReturn(body, scope, accept); });
        }
        scope.resize(outer);
        return holds;
    }

    /** The declaration of the text [name] holds: its own, or that of the local it is only another name of. */
    static const Declared* declaration(const std::vector<Declared>& scope, std::string name) {
        const Declared* found = nullptr;
        for (size_t i = scope.size(); i-- > 0;) {
            if (scope[i].local.name != name) continue;
            found = &scope[i];
            const IrExprVar* other = variable(found->local.initializer);
            if (!other || assigns(*found->block, found->at + 1, name)) break;
            name = other->name;
        }
        return found;
    }

    /** The functions that hand new text to whoever calls them: all that could, less each found to answer with someone's, until none does. */
    void findGivers() {
        std::vector<const IrFunction*> left;
        for (const auto& [name, f] : functions) {
            if (shared.contains(name) || !isText(f->returnType)) continue;
            if (f->isPrecompiled) {
                if (given.gives.contains(name)) gives.add(name);
                if (given.makes.contains(name)) makes.add(name);
                continue;
            }
            if (f->isTask || f->isReactive || f->body.empty()) continue;
            gives.add(name);
            left.push_back(f);
        }
        // Until they are settled, any of them may build what it gives.
        Answers hopeful = [this](const IrExpr& call) {
            IrAnsweredText found = answer(call);
            return found == IrAnsweredText::CONSTANT ? IrAnsweredText::LOOSE : found;
        };
        for (bool changed = true; changed;) {
            changed = false;
            for (size_t i = left.size(); i-- > 0;) {
                std::vector<Declared> scope;
                bool all = everyReturn(left[i]->body, scope, [&](const IrExpr& value, const std::vector<Declared>& locals) {
                    if (const IrExprVar* v = variable(value); v && !isNull(value)) {
                        const Declared* d = declaration(locals, v->name);
                        std::optional<Use> use = d ? owner(d->local, *d->block, d->at, true, hopeful) : std::nullopt;
                        return use && use->returned;
                    }
                    return loose(value, hopeful);
                });
                if (all) continue;
                gives.remove(left[i]->name);
                left.erase(left.begin() + (std::ptrdiff_t)i);
                changed = true;
            }
        }
        Answers known = [this](const IrExpr& call) { return answer(call); };
        for (bool changed = true; changed;) {
            changed = false;
            for (const IrFunction* f : left) {
                if (makes.contains(f->name)) continue;
                std::vector<Declared> scope;
                bool none = everyReturn(f->body, scope, [&](const IrExpr& value, const std::vector<Declared>& locals) {
                    const IrExprVar* v = variable(value);
                    const Declared* d = v ? declaration(locals, v->name) : nullptr;
                    return d ? !owner(d->local, *d->block, d->at, true, known) : !builds(value, known);
                });
                if (none) continue;
                makes.add(f->name);
                changed = true;
            }
        }
    }

    // -- Rewriting ------------------------------------------------------------------------------

    IrExpr call(const char* name, const IrExpr& value, const IrType& type) { return make(arena, IrExprCall{name, {value}, type, {}, name == COPY_TEXT ? IrAnsweredText::LOOSE : IrAnsweredText::HELD}); }

    IrStmt freeing(const IrExpr& value) { return make(arena, IrStmtExprStmt{call(FREE_TEXT, value, IrTypes::unit())}); }

    /** [expr], a text, as one no one else holds: what is someone's is copied, on the path where it is. */
    IrExpr own(const IrExpr& expr) {
        if (loose(expr, marked)) return expr;
        if (const IrExpr* alone = textAlone(expr)) return own(*alone);
        if (std::optional<std::pair<IrExpr, IrExpr>> of = choice(expr)) {
            of->first = own(of->first);
            of->second = own(of->second);
            if (const IrExprIfExpr* e = as<IrExprIfExpr>(expr)) return make(arena, IrExprIfExpr{e->condition, of->first, of->second, e->type});
            if (const IrExprCatchExpr* e = as<IrExprCatchExpr>(expr)) {
                IrExprCatchExpr c = *e;
                c.expr = of->first;
                c.fallback = of->second;
                return make(arena, std::move(c));
            }
            IrExprCall c = cast<IrExprCall>(expr);
            c.args = {of->first, of->second};
            return make(arena, std::move(c));
        }
        if (const IrExprNumCast* seen = as<IrExprNumCast>(expr); seen && isText(seen->value)) {
            IrExprNumCast c = *seen;
            c.value = own(c.value);
            return make(arena, std::move(c));
        }
        return call(COPY_TEXT, expr, typeOf(expr));
    }

    /** [expr], an operand that is only looked at, lent when it is text built for that. */
    IrExpr lent(const IrExpr& expr) {
        if (const IrExprNumCast* seen = as<IrExprNumCast>(expr); seen && isErased(seen->type)) {
            IrExprNumCast c = *seen;
            c.value = lent(c.value);
            return same(c.value, seen->value) ? expr : IrExpr(make(arena, std::move(c)));
        }
        return isText(expr) && builds(expr, marked) ? call(LENT_TEXT, own(expr), typeOf(expr)) : expr;
    }

    static bool same(const IrExpr& a, const IrExpr& b) { return a.v == b.v; }

    /** What a text is written into - a print, a template, a join - frees one built for it. */
    IrExpr joined(const IrExpr& expr) { return isText(expr) && builds(expr, marked) ? own(expr) : expr; }

    /** [stmts] with every call marked by the text it answers with, and every text built for one operation freed by it. */
    Stmts prepared(const Stmts& stmts) {
        std::function<IrExpr(const IrExpr&)> instead;
        Rewriter rewriter{arena, [&](const IrExpr& e) { return instead(e); }, {}, [&](Stmts body) { return settled(std::move(body)); }, {}, true};
        instead = [&](const IrExpr& e) -> IrExpr {
            switch (e.kind()) {
                case IrExprKind::Call: {
                    IrExprCall c = cast<IrExprCall>(e);
                    c.args = rewriter.all(std::move(c.args));
                    c.receiver = rewriter.expr(c.receiver);
                    // A text written as text is that text.
                    if (builtin(c, Intrinsics::TO_STRING) && c.args.size() == 1 && irIs<IrTypeString>(typeOf(c.args[0]))) return c.args[0];
                    if (isText(c.type) && c.name != Intrinsics::NULL_COALESCE) c.text = answer(e);
                    if (prints(c)) {
                        for (IrExpr& a : c.args) a = irIs<IrTypeString>(typeOf(a)) ? joined(a) : lent(a);
                    } else {
                        for (size_t i = 0; i < c.args.size(); i++) {
                            if (lends(c, i)) c.args[i] = lent(c.args[i]);
                        }
                    }
                    return make(arena, std::move(c));
                }
                case IrExprKind::MethodCall: {
                    IrExprMethodCall c = cast<IrExprMethodCall>(e);
                    c.target = rewriter.expr(c.target);
                    c.args = rewriter.all(std::move(c.args));
                    if (isText(c.type)) c.text = answer(e);
                    for (size_t i = 0; i < c.args.size(); i++) {
                        if (lends(c, i)) c.args[i] = lent(c.args[i]);
                    }
                    return make(arena, std::move(c));
                }
                case IrExprKind::Binary: {
                    IrExprBinary c = cast<IrExprBinary>(e);
                    c.left = rewriter.expr(c.left);
                    c.right = rewriter.expr(c.right);
                    if (scalar(c.type) || (buildsText(e) && c.op == IrBinaryOp::MUL)) {
                        c.left = lent(c.left);
                        c.right = lent(c.right);
                    } else if (buildsText(e)) {
                        c.left = joined(c.left);
                        c.right = joined(c.right);
                    }
                    return make(arena, std::move(c));
                }
                case IrExprKind::StringTemplate: {
                    IrExprStringTemplate c = cast<IrExprStringTemplate>(e);
                    for (IrTemplatePart& p : c.parts) {
                        if (!p.isLiteral) p.expr = rewriter.expr(p.expr);
                        if (!p.isLiteral && c.parts.size() > 1) p.expr = joined(p.expr);
                    }
                    return make(arena, std::move(c));
                }
                case IrExprKind::Member: {
                    IrExprMember c = cast<IrExprMember>(e);
                    c.target = rewriter.expr(c.target);
                    if (scalar(c.type)) c.target = lent(c.target);
                    return make(arena, std::move(c));
                }
                case IrExprKind::Index: {
                    IrExprIndex c = cast<IrExprIndex>(e);
                    c.target = rewriter.expr(c.target);
                    c.index = rewriter.expr(c.index);
                    if (scalar(c.type)) c.target = lent(c.target);
                    return make(arena, std::move(c));
                }
                case IrExprKind::Lambda: {
                    IrExprLambda c = cast<IrExprLambda>(e);
                    for (auto& [_, value] : c.captureInitializers) value = rewriter.expr(value);
                    c.body = freed(c.body, false);
                    return make(arena, std::move(c));
                }
                default: return IrExpr{};
            }
        };
        Stmts out = rewriter.all(stmts);
        if (rewriter.refused) AZORA_UNREACHABLE();
        return out;
    }

    /** A block just prepared: text nothing asked for goes at once, and text a `when` looks at has a name to be freed by. */
    Stmts settled(Stmts stmts) {
        for (IrStmt& stmt : stmts) {
            if (const IrStmtExprStmt* s = as<IrStmtExprStmt>(stmt)) {
                if (isText(s->expr) && builds(s->expr, marked)) stmt = freeing(own(s->expr));
            } else if (const IrStmtTrace* s = as<IrStmtTrace>(stmt)) {
                IrStmtTrace c = *s;
                c.message = joined(c.message);
                stmt = make(arena, std::move(c));
            } else if (const IrStmtWhen* s = as<IrStmtWhen>(stmt)) {
                if (!isText(s->scrutinee) || !builds(s->scrutinee, marked)) continue;
                std::string name = "__text_when_" + std::to_string(temporary++);
                IrType type = typeOf(s->scrutinee);
                IrStmtWhen c = *s;
                c.scrutinee = make(arena, IrExprVar{name, type});
                stmt = make(arena, IrStmtScope{{make(arena, IrStmtFinDecl{name, type, s->scrutinee}), make(arena, std::move(c))}});
            }
        }
        return stmts;
    }

    /**
     * [stmts] with a text of its own for each local that is given several: a
     * copy of any that is someone's, and one for each place that keeps what the
     * local held. What was copied is then only read.
     */
    Stmts copied(const Stmts& stmts, bool givesBack) {
        Stmts out = stmts;
        for (size_t at = 0; at < out.size(); at++) {
            std::optional<Local> local = localOf(out[at]);
            std::optional<Use> use = local ? owner(*local, out, at, givesBack, marked) : std::nullopt;
            if (use && use->replaced) {
                Rewriter rewriter{arena, [&](const IrExpr& e) -> IrExpr {
                    if (is<IrExprLambda>(e)) return e;
                    const IrExprVar* v = as<IrExprVar>(e);
                    if (!v || std::find(use->kept.begin(), use->kept.end(), v) == use->kept.end()) return IrExpr{};
                    return call(COPY_TEXT, e, v->type);
                }, {}, [&](Stmts body) {
                    for (IrStmt& stmt : body) {
                        const IrStmtAssignment* s = as<IrStmtAssignment>(stmt);
                        if (!s || s->name != local->name) continue;
                        IrStmtAssignment c = *s;
                        c.value = own(c.value);
                        stmt = make(arena, std::move(c));
                    }
                    return body;
                }, {}, true};
                Stmts rest = rewriter.all(Stmts(out.begin() + (std::ptrdiff_t)at + 1, out.end()));
                if (rewriter.refused) AZORA_UNREACHABLE();
                out[at] = startingWith(out[at], own(local->initializer));
                std::copy(rest.begin(), rest.end(), out.begin() + (std::ptrdiff_t)at + 1);
            }
            out[at] = inside(arena, out[at], [&](const Stmts& body) { return copied(body, givesBack); });
        }
        return out;
    }

    // -- Freeing ---------------------------------------------------------------------------

    /** The loops entered since the local's block began: what a `break` or `continue` there may stop at. */
    using Loops = std::vector<std::optional<std::string>>;

    static bool leaves(const std::optional<std::string>& label, const Loops& loops) {
        if (!label) return loops.empty();
        return std::find(loops.begin(), loops.end(), label) == loops.end();
    }

    /** A local that owns its text: the variable, and every name [Use] found for that text. */
    struct Owner {
        IrExpr local;
        std::string name;
        OrderedSet<std::string> names;
        bool givesBack = false;
        /** Where in its block the text stops being its own; the block's size when it never does. */
        size_t end = 0;
    };

    /** [stmts], within the block of [owner], freeing its text before each way out of that block and before it is given another. */
    Stmts freedAtExits(const Stmts& stmts, const Owner& owner, const Loops& loops) {
        Stmts out;
        for (const IrStmt& stmt : stmts) {
            Loops inner = loops;
            if (const IrStmtWhile* s = as<IrStmtWhile>(stmt)) inner.push_back(s->label);
            else if (const IrStmtFor* s = as<IrStmtFor>(stmt)) inner.push_back(s->label);
            else if (const IrStmtForEach* s = as<IrStmtForEach>(stmt)) inner.push_back(s->label);
            else if (const IrStmtLoop* s = as<IrStmtLoop>(stmt)) inner.push_back(s->label);
            switch (stmt.kind()) {
                case IrStmtKind::Return: {
                    const IrStmtReturn& s = cast<IrStmtReturn>(stmt);
                    const IrExprVar* whole = s.value && owner.givesBack ? variable(s.value) : nullptr;
                    if (whole && owner.names.contains(whole->name)) {
                        out.push_back(stmt);
                        break;
                    }
                    if (!s.value || !mentions(stmt, owner.names)) {
                        out.push_back(freeing(owner.local));
                        out.push_back(stmt);
                        break;
                    }
                    // The result is worked out from the text before it goes.
                    std::string result = "__text_return_" + std::to_string(temporary++);
                    IrType type = typeOf(s.value);
                    out.push_back(make(arena, IrStmtFinDecl{result, type, s.value}));
                    out.push_back(freeing(owner.local));
                    out.push_back(make(arena, IrStmtReturn{make(arena, IrExprVar{result, type})}));
                    break;
                }
                case IrStmtKind::Break:
                    if (leaves(cast<IrStmtBreak>(stmt).label, loops)) out.push_back(freeing(owner.local));
                    out.push_back(stmt);
                    break;
                case IrStmtKind::Continue:
                    if (leaves(cast<IrStmtContinue>(stmt).label, loops)) out.push_back(freeing(owner.local));
                    out.push_back(stmt);
                    break;
                case IrStmtKind::Assignment: {
                    IrStmtAssignment c = cast<IrStmtAssignment>(stmt);
                    if (c.name != owner.name) {
                        out.push_back(stmt);
                        break;
                    }
                    // The new text may be made from the old one, and making it may fail.
                    std::string next = "__text_next_" + std::to_string(temporary++);
                    IrType type = typeOf(owner.local);
                    out.push_back(make(arena, IrStmtFinDecl{next, type, own(c.value)}));
                    out.push_back(freeing(owner.local));
                    c.value = make(arena, IrExprVar{next, type});
                    out.push_back(make(arena, std::move(c)));
                    break;
                }
                default: out.push_back(inside(arena, stmt, [&](const Stmts& body) { return freedAtExits(body, owner, inner); })); break;
            }
        }
        return out;
    }

    static bool endsElsewhere(const Stmts& stmts) {
        if (stmts.empty()) return false;
        IrStmtKind last = stmts.back().kind();
        return last == IrStmtKind::Return || last == IrStmtKind::Break || last == IrStmtKind::Continue || last == IrStmtKind::Throw;
    }

    /** [stmt], a local's declaration, starting with [value]. */
    IrStmt startingWith(const IrStmt& stmt, const IrExpr& value) {
        auto with = [&](auto c) {
            c.initializer = value;
            return IrStmt(make(arena, std::move(c)));
        };
        if (const IrStmtVarDecl* d = as<IrStmtVarDecl>(stmt)) return with(*d);
        if (const IrStmtFinDecl* d = as<IrStmtFinDecl>(stmt)) return with(*d);
        return with(cast<IrStmtLetDecl>(stmt));
    }

    /** A block: last local first, so that each one's exits include those written for the locals after it. */
    Stmts owned(const Stmts& stmts, bool givesBack) {
        // What each local does with its text is read before the code after it is changed.
        std::vector<std::optional<Owner>> owners(stmts.size());
        for (size_t at = 0; at < stmts.size(); at++) {
            std::optional<Local> local = localOf(stmts[at]);
            if (!local) continue;
            IrExpr variable = make(arena, IrExprVar{local->name, local->type});
            std::optional<Use> use = owner(*local, stmts, at, givesBack, marked);
            if (use && use->kept.empty()) {
                owners[at] = Owner{variable, local->name, use->names, givesBack, stmts.size()};
            } else if (auto [names, end] = untilKept(*local, stmts, at, givesBack); end > at + 1) {
                owners[at] = Owner{variable, local->name, names, givesBack, end};
            }
        }
        // What stands in place of each statement.
        std::vector<Stmts> parts(stmts.size());
        for (size_t at = stmts.size(); at-- > 0;) {
            IrStmt stmt = inside(arena, stmts[at], [&](const Stmts& body) { return owned(body, givesBack); });
            const std::optional<Owner>& owner = owners[at];
            if (owner) stmt = startingWith(stmt, own(localOf(stmt)->initializer));
            parts[at] = {stmt};
            if (!owner) continue;
            for (size_t i = at + 1; i < owner->end; i++) parts[i] = freedAtExits(parts[i], *owner, {});
            if (owner->end == stmts.size() && !endsElsewhere(parts.back())) parts.back().push_back(freeing(owner->local));
        }
        Stmts out;
        for (const Stmts& part : parts) out.insert(out.end(), part.begin(), part.end());
        return out;
    }

    /** [stmts], a function's body or a closure's, freeing its text. [givesBack]: what it returns is its caller's to free. */
    Stmts freed(const Stmts& stmts, bool givesBack) {
        return owned(copied(prepared(stmts), givesBack), givesBack);
    }

    /** `return if c then s else t` as two returns, where a variable is among what it chooses from. */
    Stmts parted(const Stmts& stmts) {
        Stmts out;
        for (const IrStmt& stmt : stmts) {
            const IrStmtReturn* s = as<IrStmtReturn>(stmt);
            const IrExprIfExpr* e = s ? as<IrExprIfExpr>(s->value) : nullptr;
            if (!e || !isText(e->type) || !choosesVariable(s->value)) {
                out.push_back(inside(arena, stmt, [this](const Stmts& body) { return parted(body); }));
                continue;
            }
            IrStmt then = make(arena, IrStmtReturn{e->thenExpr});
            IrStmt other = make(arena, IrStmtReturn{e->elseExpr});
            out.push_back(make(arena, IrStmtIf{e->condition, parted({then}), parted({other})}));
        }
        return out;
    }

    static bool choosesVariable(const IrExpr& expr) {
        if (const IrExprIfExpr* e = as<IrExprIfExpr>(expr)) return choosesVariable(e->thenExpr) || choosesVariable(e->elseExpr);
        return variable(expr) && !isNull(expr);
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

bool looseText(const IrExpr& expr) { return loose(expr, marked) && builds(expr, marked); }

Lowered lower(Arena& arena, const IrProgram& program, const Facts& given, bool open) {
    Pass pass{arena, given, open};
    Lowered out{program, {}};
    for (IrTopLevel& item : out.program.items) {
        const IrTopLevelFunc* f = as<IrTopLevelFunc>(item);
        if (!f || !isText(f->function.returnType) || f->function.body.empty()) continue;
        IrTopLevelFunc c = *f;
        c.function.body = pass.parted(c.function.body);
        item = make(arena, std::move(c));
    }
    for (const IrTopLevel& item : out.program.items) {
        if (const IrTopLevelExtern* e = as<IrTopLevelExtern>(item); e && e->foreign) pass.foreign.set(e->name, irIs<IrTypeString>(e->returnType));
    }
    for (const IrFunction* f : out.program.functions()) {
        if (pass.functions.contains(f->name)) pass.shared.add(f->name);
        pass.functions.set(f->name, f);
    }
    for (const IrSpecTable& table : out.program.specTables) pass.specs.set(table.specName, &table);
    pass.findReads();
    pass.findGivers();
    out.facts = Facts{pass.reads, pass.gives, pass.makes};
    for (IrTopLevel& item : out.program.items) {
        if (const IrTopLevelFunc* f = as<IrTopLevelFunc>(item)) {
            if (f->function.isReactive || f->function.body.empty()) continue;
            IrTopLevelFunc c = *f;
            c.function.body = pass.freed(c.function.body, pass.gives.contains(c.function.name));
            item = make(arena, std::move(c));
        } else if (const IrTopLevelTest* t = as<IrTopLevelTest>(item)) {
            IrTopLevelTest c = *t;
            c.body = pass.freed(c.body, false);
            item = make(arena, std::move(c));
        }
    }
    return out;
}

}  // namespace TextCleanup
}  // namespace azora
