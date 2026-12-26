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

/** [type], or what it is when there is one. */
const IrType& present(const IrType& type) {
    const IrTypeNullable* optional = irAs<IrTypeNullable>(type);
    return optional ? optional->inner : type;
}

/** A type parameter's value, or one that may be missing. */
bool isErased(const IrType& type) { return irIs<IrTypeAny>(present(type)); }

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

/** Whether [expr] was marked as answering with text that is whoever asked's to free. */
bool given(const IrExpr& expr) {
    if (const IrExprCall* c = as<IrExprCall>(expr)) return c->givesText;
    if (const IrExprMethodCall* c = as<IrExprMethodCall>(expr)) return c->givesText;
    const IrExprMember* m = as<IrExprMember>(expr);
    return m && m->givesText;
}

/** Text that is in the program itself: nothing holds it, and nothing frees it. */
bool constant(const IrExpr& expr) {
    return is<IrExprStringLiteral>(expr) || is<IrExprEnumLiteral>(expr) || is<IrExprEnumToString>(expr) || isNull(expr) || irIs<IrTypeNothing>(typeOf(expr));
}

/** Whether [expr] is text made for it there and then, on some path at least. */
bool builds(const IrExpr& expr) {
    if (buildsText(expr) || given(expr)) return true;
    if (const IrExpr* alone = textAlone(expr)) return builds(*alone);
    if (std::optional<std::pair<IrExpr, IrExpr>> of = choice(expr)) return builds(of->first) || builds(of->second);
    const IrExprNumCast* seen = as<IrExprNumCast>(expr);
    return seen && (isText(seen->type) || isErased(seen->type)) && builds(seen->value);
}

/** Whether [expr] is text no one else holds on any path: made there and then, or a constant, or none. */
bool loose(const IrExpr& expr) {
    if (constant(expr) || buildsText(expr) || given(expr)) return true;
    if (const IrExpr* alone = textAlone(expr)) return loose(*alone);
    if (std::optional<std::pair<IrExpr, IrExpr>> of = choice(expr)) return loose(of->first) && loose(of->second);
    const IrExprNumCast* seen = as<IrExprNumCast>(expr);
    return seen && (isText(seen->type) || isErased(seen->type)) && loose(seen->value);
}

/** Runs [visit] on each expression [expr] is made of. The code of a closure is not run by making one. */
void eachPart(const IrExpr& expr, const std::function<void(const IrExpr&)>& visit) {
    auto all = [&](const std::vector<IrExpr>& exprs) {
        for (const IrExpr& e : exprs) visit(e);
    };
    switch (expr.kind()) {
        case IrExprKind::Binary: visit(cast<IrExprBinary>(expr).left); return visit(cast<IrExprBinary>(expr).right);
        case IrExprKind::Unary: return visit(cast<IrExprUnary>(expr).operand);
        case IrExprKind::Call: all(cast<IrExprCall>(expr).args); return visit(cast<IrExprCall>(expr).receiver);
        case IrExprKind::MethodCall: visit(cast<IrExprMethodCall>(expr).target); return all(cast<IrExprMethodCall>(expr).args);
        case IrExprKind::StructCtor: return all(cast<IrExprStructCtor>(expr).args);
        case IrExprKind::ArrayLiteral: return all(cast<IrExprArrayLiteral>(expr).elements);
        case IrExprKind::SetLit: return all(cast<IrExprSetLit>(expr).elements);
        case IrExprKind::TupleLit: return all(cast<IrExprTupleLit>(expr).elements);
        case IrExprKind::VariantLit: return all(cast<IrExprVariantLit>(expr).elements);
        case IrExprKind::MapLit:
            for (const auto& [key, value] : cast<IrExprMapLit>(expr).entries) visit(key), visit(value);
            return;
        case IrExprKind::Index: visit(cast<IrExprIndex>(expr).target); return visit(cast<IrExprIndex>(expr).index);
        case IrExprKind::Member: return visit(cast<IrExprMember>(expr).target);
        case IrExprKind::TupleAccess: return visit(cast<IrExprTupleAccess>(expr).target);
        case IrExprKind::StringTemplate:
            for (const IrTemplatePart& p : cast<IrExprStringTemplate>(expr).parts) {
                if (!p.isLiteral) visit(p.expr);
            }
            return;
        case IrExprKind::CatchExpr: visit(cast<IrExprCatchExpr>(expr).expr); return visit(cast<IrExprCatchExpr>(expr).fallback);
        case IrExprKind::IfExpr:
            visit(cast<IrExprIfExpr>(expr).condition);
            visit(cast<IrExprIfExpr>(expr).thenExpr);
            return visit(cast<IrExprIfExpr>(expr).elseExpr);
        case IrExprKind::NumCast: return visit(cast<IrExprNumCast>(expr).value);
        case IrExprKind::EnumToString: return visit(cast<IrExprEnumToString>(expr).value);
        case IrExprKind::Await: return visit(cast<IrExprAwait>(expr).value);
        case IrExprKind::Spread: return visit(cast<IrExprSpread>(expr).array);
        case IrExprKind::Lambda:
            for (const auto& [_, value] : cast<IrExprLambda>(expr).captureInitializers) visit(value);
            return;
        default: return;
    }
}

/** Runs [visit] on each expression [stmt] evaluates itself, outside the blocks it holds. */
void eachExpr(const IrStmt& stmt, const std::function<void(const IrExpr&)>& visit) {
    if (std::optional<Local> local = localOf(stmt)) return visit(local->initializer);
    switch (stmt.kind()) {
        case IrStmtKind::Exchange: visit(cast<IrStmtExchange>(stmt).left); return visit(cast<IrStmtExchange>(stmt).right);
        case IrStmtKind::Assignment: return visit(cast<IrStmtAssignment>(stmt).value);
        case IrStmtKind::IndexAssign:
            visit(cast<IrStmtIndexAssign>(stmt).target);
            visit(cast<IrStmtIndexAssign>(stmt).index);
            return visit(cast<IrStmtIndexAssign>(stmt).value);
        case IrStmtKind::MemberAssign: visit(cast<IrStmtMemberAssign>(stmt).target); return visit(cast<IrStmtMemberAssign>(stmt).value);
        case IrStmtKind::Return: return visit(cast<IrStmtReturn>(stmt).value);
        case IrStmtKind::ExprStmt: return visit(cast<IrStmtExprStmt>(stmt).expr);
        case IrStmtKind::Throw: return visit(cast<IrStmtThrow>(stmt).value);
        case IrStmtKind::Yield: return visit(cast<IrStmtYield>(stmt).value);
        case IrStmtKind::Assert: visit(cast<IrStmtAssert>(stmt).condition); return visit(cast<IrStmtAssert>(stmt).message);
        case IrStmtKind::Trace:
            visit(cast<IrStmtTrace>(stmt).level);
            visit(cast<IrStmtTrace>(stmt).message);
            return visit(cast<IrStmtTrace>(stmt).displayLevel);
        case IrStmtKind::If: return visit(cast<IrStmtIf>(stmt).condition);
        case IrStmtKind::While: return visit(cast<IrStmtWhile>(stmt).condition);
        case IrStmtKind::For:
            visit(cast<IrStmtFor>(stmt).start);
            visit(cast<IrStmtFor>(stmt).end);
            return visit(cast<IrStmtFor>(stmt).step);
        case IrStmtKind::ForEach: return visit(cast<IrStmtForEach>(stmt).iterable);
        case IrStmtKind::When:
            visit(cast<IrStmtWhen>(stmt).scrutinee);
            for (const IrWhenBranch& b : cast<IrStmtWhen>(stmt).branches) {
                for (const IrExpr& p : b.patterns) visit(p);
            }
            return;
        case IrStmtKind::Effect: return visit(cast<IrStmtEffect>(stmt).condition);
        default: return;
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
        case IrStmtKind::Defer: return visit(cast<IrStmtDefer>(stmt).body);
        case IrStmtKind::Effect: return visit(cast<IrStmtEffect>(stmt).body);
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

/** The variable at the root of the place [expr] names; null for what is no place in one. */
const IrExprVar* root(const IrExpr& expr) {
    if (const IrExprNumCast* seen = as<IrExprNumCast>(expr)) return root(seen->value);
    if (const IrExprMember* m = as<IrExprMember>(expr)) return root(m->target);
    if (const IrExprIndex* i = as<IrExprIndex>(expr)) return root(i->target);
    if (const IrExprTupleAccess* t = as<IrExprTupleAccess>(expr)) return root(t->target);
    return as<IrExprVar>(expr);
}

/** The variable a text is read from as it is: `s`, and `s` seen as the text an optional holds, or as a type parameter's value. */
const IrExprVar* variable(const IrExpr& expr) {
    if (const IrExprNumCast* seen = as<IrExprNumCast>(expr)) return holdsText(expr) && holdsText(seen->value) ? variable(seen->value) : nullptr;
    return as<IrExprVar>(expr);
}

struct Pass {
    Arena& arena;
    const Facts& before;
    /** More implementers of the specs may come. */
    bool open = false;
    OrderedMap<std::string, const IrFunction*> functions;
    /** Names more than one function has: a call there does not say which. */
    OrderedSet<std::string> shared;
    OrderedMap<std::string, const IrSpecTable*> specs;
    OrderedMap<std::string, const IrTopLevelStruct*> packs;
    OrderedMap<std::string, const IrVariantShape*> variants;
    /** Functions outside the compiler (`bridge .C`), whatever they are named, and whether each answers with a `String`: a copy the call makes. */
    OrderedMap<std::string, bool> foreign;
    /** The program's variables, with their types. */
    OrderedMap<std::string, IrType> globals;
    /** Those of them worked out when first read. */
    OrderedSet<std::string> late;
    OrderedSet<std::string> quiet;
    int32_t temporary = 0;

    // -- What calls do --------------------------------------------------------------------

    const IrSpecTable* specOf(const IrExpr& target) const {
        IrType type = typeOf(target);
        const IrTypeNamed* named = irAs<IrTypeNamed>(type);
        const IrSpecTable* const* table = named ? specs.get(named->name) : nullptr;
        return table ? *table : nullptr;
    }

    const IrSpecMethod* memberOf(const IrExpr& target, const std::string& name) const {
        const IrSpecTable* table = specOf(target);
        if (!table) return nullptr;
        for (const IrSpecMethod& m : table->methods) {
            if (m.name == name) return &m;
        }
        return nullptr;
    }

    /** The functions that implement member [name] of [target]'s spec; none when they are not all known. */
    std::vector<std::string> implementers(const IrExpr& target, const std::string& name) const {
        std::vector<std::string> out;
        const IrSpecTable* table = open ? nullptr : specOf(target);
        if (!table) return out;
        for (const IrSpecImpl& impl : table->impls) {
            const std::string* function = impl.methodFuncs.get(name);
            if (!function || !functions.contains(*function)) return {};
            out.push_back(*function);
        }
        return out;
    }

    /** Whether the call [c] is of the compiler's own [local]. */
    bool builtin(const IrExprCall& c, const char* local) const {
        return !c.receiver && !functions.contains(c.name) && !foreign.contains(c.name) && symbolDenotes(c.name, local);
    }

    /** Whether the call [c] is of one of the compiler's own operations, which are no function of the program. */
    bool operation(const IrExprCall& c) const { return !c.receiver && !functions.contains(c.name) && !foreign.contains(c.name); }

    /** Whether the call [c] writes its argument out, freeing one built for that itself. */
    bool prints(const IrExprCall& c) const { return builtin(c, Intrinsics::PRINTLN) || builtin(c, Intrinsics::PRINT); }

    /** Whether the operation [c] only looks at the texts it is given: it writes one out, answers a question about one or makes something else of it. */
    bool looks(const IrExprCall& c) const {
        // The compiler's dispatchers over a type parameter's type compare and hash a text's characters.
        for (const char* name : {"__witness_same", "__witness_equal", "__witness_hash"}) {
            if (c.name == name) return true;
        }
        static const char* const looking[] = {"stringLength", "charAt",    "ord",      "isDigit", "isAlpha", "startsWith", "endsWith",
                                              "contains",     "indexOf",   "toChars",  "substring", "envVar", "hasEnvVar",  "_fsExists",
                                              "_fsRead",      "_fsWrite",  "_commandParts"};
        return std::any_of(std::begin(looking), std::end(looking), [&](const char* name) { return builtin(c, name); });
    }

    /** Whether the text the call [c] answers with was made for whoever asks. */
    bool gives(const IrExprCall& c) const {
        if (c.receiver) return true;
        if (const IrFunction* const* f = functions.get(c.name)) return !shared.contains(c.name) && !(*f)->lendsResult && !(*f)->isTask;
        if (const bool* text = foreign.get(c.name)) return *text;
        // What the system is asked is copied for whoever asks.
        for (const char* name : {"substring", "fromChars", "envVar", "_fsRead", "_commandParts"}) {
            if (builtin(c, name)) return true;
        }
        // `toString(5)` writes the number.
        if (builtin(c, Intrinsics::TO_STRING) && c.args.size() == 1) {
            IrType type = typeOf(c.args[0]);
            return scalar(type) && !irIs<IrTypeBool>(type);
        }
        return false;
    }

    // -- What a piece of code lets go of ------------------------------------------------------

    /** What [destructors] found for each type, by its key. */
    OrderedMap<std::string, std::optional<OrderedSet<std::string>>> destroying;

    /** The functions that run when a value of [type] is destroyed; none when they are not known. */
    const std::optional<OrderedSet<std::string>>& destructors(const IrType& type) {
        static const std::optional<OrderedSet<std::string>> nothing{std::in_place};
        static const std::optional<OrderedSet<std::string>> unknown;
        const IrType& held = present(type);
        if (scalar(held) || irIs<IrTypeString>(held)) return nothing;
        if (!irIs<IrTypeNamed>(held) && !irIs<IrTypeArray>(held) && !irIs<IrTypeTuple>(held)) return unknown;
        std::string key = irKey(held);
        if (const auto* known = destroying.get(key)) return *known;
        // One that holds its own type adds nothing more.
        destroying.set(key, nothing);
        std::optional<OrderedSet<std::string>> found{std::in_place};
        auto add = [&](const IrType& part) {
            const std::optional<OrderedSet<std::string>>& inner = destructors(part);
            if (!inner) found = std::nullopt;
            else if (found) for (const std::string& f : *inner) found->add(f);
        };
        if (const IrTypeArray* array = irAs<IrTypeArray>(held)) {
            add(array->element);
        } else if (const IrTypeTuple* tuple = irAs<IrTypeTuple>(held)) {
            for (const IrType& part : tuple->elements) add(part);
        } else {
            const std::string& name = irCast<IrTypeNamed>(held).name;
            const IrTopLevelStruct* const* pack = packs.get(name);
            const IrVariantShape* const* shape = variants.get(name);
            if (functions.contains(name + "_dtor")) found->add(name + "_dtor");
            for (size_t i = 0; pack && i < (*pack)->fields.size(); i++) {
                if ((*pack)->fields[i].ownsValue) add((*pack)->fields[i].type);
            }
            for (size_t i = 0; shape && i < (*shape)->cases.size(); i++) {
                for (const IrVariantPayload& p : (*shape)->cases[i].payloads) {
                    if (!p.borrowed) add(p.cell);
                }
            }
            if (specs.contains(name)) found = std::nullopt;
        }
        destroying.set(key, found);
        return *destroying.get(key);
    }

    /** Whether some code lets go of no text but that of its own variables. */
    struct Quiet {
        Pass& pass;
        /** The variables the code declares, and whether each owns the pack it holds. */
        std::vector<std::pair<std::string, bool>> own = {};
        /** Where the functions called are listed rather than asked about; null once they are known. */
        OrderedSet<std::string>* calls = nullptr;

        const bool* owned(const std::string& name) const {
            for (size_t i = own.size(); i-- > 0;) {
                if (own[i].first == name) return &own[i].second;
            }
            return nullptr;
        }

        bool called(const std::string& name) {
            if (pass.shared.contains(name)) return false;
            if (!calls) return pass.quiet.contains(name);
            calls->add(name);
            return true;
        }

        bool implemented(const IrExpr& target, const std::string& name) {
            std::vector<std::string> known = pass.implementers(target, name);
            return !known.empty() && std::all_of(known.begin(), known.end(), [&](const std::string& f) { return called(f); });
        }

        /** Whether destroying a value of [type] runs no code that lets go of another's text. */
        bool destroyed(const IrType& type) {
            const std::optional<OrderedSet<std::string>>& run = pass.destructors(type);
            return run && std::all_of(run->begin(), run->end(), [&](const std::string& f) { return called(f); });
        }

        bool parts(const IrExpr& expr) {
            bool all = true;
            eachPart(expr, [&](const IrExpr& e) { all = all && this->expr(e); });
            return all;
        }

        bool call(const IrExprCall& c) {
            // A closure may do anything, and code outside the compiler may call back into the program.
            if (c.receiver || pass.foreign.contains(c.name)) return false;
            if (pass.functions.contains(c.name)) return called(c.name);
            if (c.name == "__purge" || c.name == "__take") {
                // A text taken from a place stays there: it is `Copy`.
                if (c.name == "__take" && isText(c.args[0])) return true;
                const IrExprVar* place = root(c.args[0]);
                return place && owned(place->name) && (c.name == "__take" || destroyed(typeOf(c.args[0])));
            }
            if (c.name == "__temporary" || c.name == "__temporaryUnlessReturned") return destroyed(typeOf(c.args[0]));
            if (c.name.compare(0, 10, "__witness_") == 0) return false;
            for (const char* name : {"__replace", "__derefAssign", "__free", "__launch", "async", "__delay", "__inject"}) {
                if (c.name == name) return false;
            }
            return !pass.builtin(c, Intrinsics::CANCEL);
        }

        bool member(const IrExprMethodCall& m) {
            IrType target = typeOf(m.target);
            if (!irIs<IrTypeArray>(target) && !irIs<IrTypeSet>(target) && !irIs<IrTypeMap>(target)) return implemented(m.target, m.name);
            for (const char* name : {"add", "insert", "contains", "containsKey", "get", "isEmpty", "isNotEmpty"}) {
                if (m.name == name) return true;
            }
            return false;
        }

        /** What a value of [type] is written out as is known without running any code. */
        static bool shown(const IrType& type) { return !irIs<IrTypeNamed>(present(type)) && !isErased(type); }

        bool expr(const IrExpr& expr) {
            switch (expr.kind()) {
                case IrExprKind::Var: return !pass.late.contains(cast<IrExprVar>(expr).name);
                case IrExprKind::Await: return false;
                case IrExprKind::Call:
                    if (!call(cast<IrExprCall>(expr))) return false;
                    break;
                case IrExprKind::MethodCall:
                    if (!member(cast<IrExprMethodCall>(expr))) return false;
                    break;
                case IrExprKind::Member: {
                    const IrExprMember& m = cast<IrExprMember>(expr);
                    if (pass.specOf(m.target) && !implemented(m.target, m.name)) return false;
                    break;
                }
                case IrExprKind::StringTemplate:
                    for (const IrTemplatePart& p : cast<IrExprStringTemplate>(expr).parts) {
                        if (!p.isLiteral && !shown(typeOf(p.expr))) return false;
                    }
                    break;
                default: break;
            }
            return parts(expr);
        }

        bool all(const Stmts& stmts, size_t from = 0) {
            size_t outer = own.size();
            bool quiet = true;
            for (size_t i = from; quiet && i < stmts.size(); i++) quiet = stmt(stmts[i]);
            own.resize(outer);
            return quiet;
        }

        bool stmt(const IrStmt& stmt) {
            bool quiet = true;
            eachExpr(stmt, [&](const IrExpr& e) { quiet = quiet && expr(e); });
            if (!quiet) return false;
            if (std::optional<Local> local = localOf(stmt)) {
                // Worked out where it is read, which is not said there.
                if (local->deferred) return false;
                own.emplace_back(local->name, local->ownsValue);
                return true;
            }
            size_t outer = own.size();
            switch (stmt.kind()) {
                case IrStmtKind::Exchange:
                case IrStmtKind::Effect:
                case IrStmtKind::Yield:
                    return false;
                case IrStmtKind::Assignment: {
                    const IrStmtAssignment& s = cast<IrStmtAssignment>(stmt);
                    return owned(s.name) || scalar(typeOf(s.value));
                }
                case IrStmtKind::MemberAssign: {
                    const IrStmtMemberAssign& s = cast<IrStmtMemberAssign>(stmt);
                    const IrExprVar* pack = as<IrExprVar>(s.target);
                    const bool* owns = pack ? owned(pack->name) : nullptr;
                    return (owns && *owns) || scalar(typeOf(s.value));
                }
                case IrStmtKind::IndexAssign: return scalar(typeOf(cast<IrStmtIndexAssign>(stmt).value));
                case IrStmtKind::For: {
                    const IrStmtFor& s = cast<IrStmtFor>(stmt);
                    own.emplace_back(s.counter, false);
                    if (s.indexName) own.emplace_back(*s.indexName, false);
                    break;
                }
                case IrStmtKind::ForEach: {
                    const IrStmtForEach& s = cast<IrStmtForEach>(stmt);
                    own.emplace_back(s.elem, false);
                    if (s.indexName) own.emplace_back(*s.indexName, false);
                    break;
                }
                case IrStmtKind::Try:
                    if (cast<IrStmtTry>(stmt).catchName) own.emplace_back(*cast<IrStmtTry>(stmt).catchName, false);
                    break;
                case IrStmtKind::When:
                    for (const IrWhenBranch& b : cast<IrStmtWhen>(stmt).branches) {
                        for (const IrExpr& p : b.patterns) {
                            const IrExprSlotPattern* slot = as<IrExprSlotPattern>(p);
                            for (size_t i = 0; slot && i < slot->bindings.size(); i++) own.emplace_back(slot->bindings[i], false);
                        }
                    }
                    break;
                default: break;
            }
            eachBlock(stmt, [&](const Stmts& body) { quiet = quiet && all(body); });
            own.resize(outer);
            return quiet;
        }
    };

    /** The functions that let go of no text but their own: all that could, less each that does itself, and each that calls one that does. */
    void findQuiet() {
        OrderedMap<std::string, std::vector<std::string>> callers;
        std::vector<std::string> loud;
        for (const auto& [name, f] : functions) {
            if (shared.contains(name)) continue;
            if (f->isPrecompiled) {
                if (before.quiet.contains(name)) quiet.add(name);
                else loud.push_back(name);
                continue;
            }
            OrderedSet<std::string> calls;
            Quiet look{*this, {}, &calls};
            for (size_t i = 0; i < f->params.size(); i++) {
                if (!f->refParams.contains((int32_t)i)) look.own.emplace_back(f->params[i].first, false);
            }
            // A task may still run when its call has returned, and a body elsewhere is not known.
            if (f->isTask || f->isReactive || f->body.empty() || !look.all(f->body)) {
                loud.push_back(name);
                continue;
            }
            quiet.add(name);
            for (const std::string& called : calls) callers.getOrPut(called, {}).push_back(name);
        }
        while (!loud.empty()) {
            std::string name = loud.back();
            loud.pop_back();
            const std::vector<std::string>* told = callers.get(name);
            if (!told) continue;
            for (const std::string& caller : *told) {
                if (!quiet.contains(caller)) continue;
                quiet.remove(caller);
                loud.push_back(caller);
            }
        }
    }

    // -- Names ----------------------------------------------------------------------------------

    struct Name {
        std::string name;
        IrType type;
        /** What it holds is a text, whatever its type says. */
        bool text = false;
        /** The local has an owner of its text's, which it lets go of itself. */
        bool owned = false;
        /** Nothing a call may run gives it another text. */
        bool stable = true;
        /** Nothing at all does, and what it holds outlives it. */
        bool lasting = true;
        /** Lazy or reactive: its text is let go of nowhere. */
        bool late = false;
    };

    /** The variables in scope, innermost last. */
    std::vector<Name> names;
    /** Where those of the closure being written begin: the ones before are captured. */
    size_t captured = 0;
    /** The names some code of the function gives another value, and those given one out of its sight: by a closure, or a call shown the place. */
    OrderedSet<std::string> assigned;
    OrderedSet<std::string> escaped;
    /** The names a `defer` looks at. */
    OrderedSet<std::string> delayed;
    /** How many `defer`s the code being written is in. */
    int32_t deferring = 0;
    /** The function's results stay where they are. */
    bool lends = false;

    const Name* find(const std::string& name) const {
        for (size_t i = names.size(); i-- > 0;) {
            if (names[i].name == name) return &names[i];
        }
        return nullptr;
    }

    void declare(const std::string& name, const IrType& type, bool text, bool owned = false, bool late = false) {
        bool again = assigned.contains(name) || escaped.contains(name);
        names.push_back(Name{name, type, text, owned, !escaped.contains(name) && !late, !again && !late, late});
    }

    void declare(const std::string& name, const IrType& type) { declare(name, type, isText(type)); }

    /** A name for a place something else may write to: what a borrowed parameter shows, or what a loop walks over. */
    void declarePlace(const std::string& name, const IrType& type) { names.push_back(Name{name, type, isText(type), false, false, false, false}); }

    /** Finds what [stmts] give another value. [inside]: a closure's code. */
    void findAssigned(const Stmts& stmts, bool inside, bool deferred) {
        std::function<void(const IrExpr&)> look = [&](const IrExpr& e) {
            if (const IrExprLambda* l = as<IrExprLambda>(e)) findAssigned(l->body, true, false);
            auto placed = [&](const IrExpr& place) {
                if (const IrExprVar* v = root(place)) assigned.add(v->name), escaped.add(v->name);
            };
            const IrExprCall* c = as<IrExprCall>(e);
            const IrFunction* const* called = c ? functions.get(c->name) : nullptr;
            const IrTypeFunction* closure = c && c->receiver ? irAs<IrTypeFunction>(typeOf(c->receiver)) : nullptr;
            const IrExprMethodCall* m = as<IrExprMethodCall>(e);
            const IrSpecMethod* member = m ? memberOf(m->target, m->name) : nullptr;
            for (size_t i = 0; c && i < c->args.size(); i++) {
                if (called && (*called)->placeParams.contains((int32_t)i)) placed(c->args[i]);
                if (closure && lendsPlace(*closure, (int32_t)i)) placed(c->args[i]);
            }
            for (size_t i = 0; m && i < m->args.size(); i++) {
                if (member && member->placeParams.contains((int32_t)i)) placed(m->args[i]);
            }
            const IrExprVar* seen = deferred ? as<IrExprVar>(e) : nullptr;
            if (seen) delayed.add(seen->name);
            eachPart(e, look);
        };
        for (const IrStmt& stmt : stmts) {
            eachExpr(stmt, look);
            if (const IrStmtAssignment* s = as<IrStmtAssignment>(stmt)) {
                assigned.add(s->name);
                if (inside) escaped.add(s->name);
            } else if (const IrStmtExchange* s = as<IrStmtExchange>(stmt)) {
                for (const IrExpr* side : {&s->left, &s->right}) {
                    if (const IrExprVar* v = root(*side)) assigned.add(v->name);
                    if (const IrExprVar* v = root(*side); v && inside) escaped.add(v->name);
                }
            }
            bool later = deferred || is<IrStmtDefer>(stmt);
            eachBlock(stmt, [&](const Stmts& body) { findAssigned(body, inside, later); });
        }
    }

    // -- How long a text that is someone else's stays -------------------------------------------

    /** Whether [holds] is true of every variable [expr] may read its text from, which is nothing but variables and constants. */
    bool namesOnly(const IrExpr& expr, const std::function<bool(const Name&)>& holds) const {
        if (constant(expr)) return true;
        if (const IrExprVar* v = as<IrExprVar>(expr)) {
            const Name* name = find(v->name);
            return name && holds(*name);
        }
        if (const IrExpr* alone = textAlone(expr)) return namesOnly(*alone, holds);
        if (std::optional<std::pair<IrExpr, IrExpr>> of = choice(expr)) return namesOnly(of->first, holds) && namesOnly(of->second, holds);
        const IrExprNumCast* seen = as<IrExprNumCast>(expr);
        return seen && holdsText(expr) && namesOnly(seen->value, holds);
    }

    /** Whether no call can let go of the text [expr] reads. */
    bool stable(const IrExpr& expr) const {
        return namesOnly(expr, [](const Name& n) { return n.stable; });
    }

    /** Whether the text [expr] reads stays as long as a local declared here. */
    bool lasting(const IrExpr& expr) const {
        return namesOnly(expr, [](const Name& n) { return n.lasting; });
    }

    // -- Rewriting ------------------------------------------------------------------------------

    IrExpr call(const char* name, const IrExpr& value, const IrType& type, bool gives = false) {
        return make(arena, IrExprCall{name, {value}, type, {}, gives});
    }

    IrExpr kept(const IrExpr& value) { return call(KEEP_TEXT, value, typeOf(value), true); }

    IrStmt freeing(const IrExpr& value) { return make(arena, IrStmtExprStmt{call(FREE_TEXT, value, IrTypes::unit())}); }

    /** [expr], a text, with an owner for whoever asks: what is someone's gets one more, on the path where it is. */
    IrExpr own(const IrExpr& expr) {
        if (loose(expr)) return expr;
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
        if (const IrExprNumCast* seen = as<IrExprNumCast>(expr); seen && holdsText(seen->value)) {
            IrExprNumCast c = *seen;
            c.value = own(c.value);
            return make(arena, std::move(c));
        }
        return kept(expr);
    }

    /** [expr], a value something keeps. */
    IrExpr keeping(const IrExpr& expr) { return holdsText(expr) ? own(expr) : expr; }

    /** [expr], an operand that is only looked at, freed after that where it was made for it. [shaken]: what it is read from may let go of it before. */
    IrExpr lent(const IrExpr& expr, bool shaken) {
        if (const IrExprNumCast* seen = as<IrExprNumCast>(expr); seen && isErased(seen->type) && holdsText(seen->value)) {
            IrExprNumCast c = *seen;
            c.value = lent(c.value, shaken);
            return make(arena, std::move(c));
        }
        if (!isText(expr) || !(builds(expr) || (shaken && !stable(expr)))) return expr;
        return call(LENT_TEXT, own(expr), typeOf(expr));
    }

    /** The text whose address [expr] is, `text as Long`; null for any other expression. */
    static const IrExpr* addressed(const IrExpr& expr) {
        const IrExprNumCast* seen = as<IrExprNumCast>(expr);
        return seen && !isText(seen->type) && !isErased(seen->type) && isText(seen->value) ? &seen->value : nullptr;
    }

    /** What a text is written into - a print, a template, a join - frees one made for it. */
    IrExpr joined(const IrExpr& expr, bool shaken) { return isText(expr) && (builds(expr) || (shaken && !stable(expr))) ? own(expr) : expr; }

    /** For each of [exprs], evaluated in turn, whether one after it may let go of a text. */
    std::vector<bool> shaking(const std::vector<IrExpr>& exprs, bool last = false) {
        std::vector<bool> out(exprs.size());
        if (std::none_of(exprs.begin(), exprs.end(), [](const IrExpr& e) { return holdsText(e) || addressed(e); })) return out;
        for (size_t i = exprs.size(); i-- > 0;) {
            out[i] = last;
            last = last || !Quiet{*this}.expr(exprs[i]);
        }
        return out;
    }

    /** Whether [expr] is part of a value made only to read it, which goes once that is done. */
    static bool passing(const IrExpr& expr) {
        if (const IrExprNumCast* seen = as<IrExprNumCast>(expr)) return passing(seen->value);
        if (const IrExprMember* m = as<IrExprMember>(expr)) return passing(m->target);
        if (const IrExprIndex* i = as<IrExprIndex>(expr)) return passing(i->target);
        if (const IrExprTupleAccess* t = as<IrExprTupleAccess>(expr)) return passing(t->target);
        const IrExprCall* c = as<IrExprCall>(expr);
        return c && c->name == "__temporary";
    }

    /** [read], a text read from [target], while that is still there. */
    IrExpr readFrom(const IrExpr& target, IrExpr read) { return holdsText(read) && passing(target) ? kept(read) : read; }

    /** Whether what is stored in [field] of [type] is the pack's own. A union does not know which of its fields it holds. */
    bool ownsField(const IrType& type, const std::string& field) const {
        const IrTypeNamed* named = irAs<IrTypeNamed>(present(type));
        const IrTopLevelStruct* const* pack = named ? packs.get(named->name) : nullptr;
        if (!pack) return true;
        for (const IrField& f : (*pack)->fields) {
            if (f.name == field) return f.ownsValue && !(*pack)->isUnion;
        }
        return true;
    }

    /** Whether the argument [index] of a constructor stays someone else's. */
    bool borrowedPart(const IrExprStructCtor& c, size_t index) const {
        if (const IrVariantShape* const* shape = variants.get(c.name)) {
            const IrVariantPayload* payload = (*shape)->payload(c, index);
            return payload && payload->borrowed;
        }
        return index < c.fieldNames.size() && !ownsField(c.type, c.fieldNames[index]);
    }

    std::vector<IrExpr> all(const std::vector<IrExpr>& exprs) {
        std::vector<IrExpr> out;
        for (const IrExpr& e : exprs) out.push_back(expr(e));
        return out;
    }

    std::vector<IrExpr> allKept(const std::vector<IrExpr>& exprs) {
        std::vector<IrExpr> out = all(exprs);
        for (IrExpr& e : out) e = keeping(e);
        return out;
    }

    /** Whether OwnershipCleanup gave the callee [expr], for a type parameter's value it keeps or hands back. */
    static bool handed(const IrExpr& expr) {
        if (const IrExprNumCast* seen = as<IrExprNumCast>(expr)) return handed(seen->value);
        const IrExprCall* c = as<IrExprCall>(expr);
        return c && (c->name == "__isolated" || c->name == "__temporaryUnlessReturned");
    }

    IrExpr rewritten(const IrExprCall& e) {
        // Places, not values: what is there is let go of as it is.
        if (operation(e) && (e.name == "__purge" || e.name == "__witness_drop" || e.name == "__dropCell")) {
            IrExprCall c = e;
            c.args = all(e.args);
            return make(arena, std::move(c));
        }
        IrExprCall c = e;
        if (operation(e) && (e.name == "async" || e.name == "__launch") && e.args.size() == 1 && is<IrExprLambda>(e.args[0])) {
            c.args = {lambda(cast<IrExprLambda>(e.args[0]), true)};
            return make(arena, std::move(c));
        }
        c.args = all(e.args);
        c.receiver = expr(e.receiver);
        c.givesText = (isText(c.type) || isErased(c.type)) && gives(e);
        if (operation(e)) return ofOperation(e, std::move(c));
        // The dispatcher that lets go of a type parameter's value takes it.
        if (c.name == "__witness_drop" && c.args.size() == 2) {
            c.args[1] = keeping(c.args[1]);
            return make(arena, std::move(c));
        }
        const IrFunction* const* callee = c.receiver ? nullptr : functions.get(c.name);
        const IrTypeFunction* closure = c.receiver ? irAs<IrTypeFunction>(typeOf(c.receiver)) : nullptr;
        bool task = callee && (*callee)->isTask && c.name != "main";
        std::vector<bool> shaken = shaking(e.args, c.receiver || !callee || !Quiet{*this}.called(c.name));
        for (size_t i = 0; i < c.args.size(); i++) {
            // The address of a text is good for the call it is given to.
            if (addressed(c.args[i])) {
                IrExprNumCast address = cast<IrExprNumCast>(c.args[i]);
                address.value = lent(address.value, shaken[i]);
                c.args[i] = make(arena, std::move(address));
                continue;
            }
            if (!holdsText(c.args[i]) || (callee && (*callee)->placeParams.contains((int32_t)i)) || (closure && lendsPlace(*closure, (int32_t)i))) continue;
            // A task may still run when its call has returned.
            if (task) {
                c.args[i] = own(c.args[i]);
                continue;
            }
            // What a closure does with a type parameter's value its type does not say, and OwnershipCleanup found out.
            bool erased = callee ? i < (*callee)->params.size() && !isText((*callee)->params[i].second) : (bool)c.receiver;
            if (!(erased && handed(e.args[i]))) c.args[i] = lent(c.args[i], shaken[i]);
        }
        return make(arena, std::move(c));
    }

    /** One of the compiler's own operations: [c] is [e] with its arguments written. */
    IrExpr ofOperation(const IrExprCall& e, IrExprCall c) {
        // A text written as text is that text, and one taken from a place stays there, being `Copy`.
        if (builtin(e, Intrinsics::TO_STRING) && c.args.size() == 1 && irIs<IrTypeString>(typeOf(c.args[0]))) return c.args[0];
        if (c.name == "__take" && isText(e.args[0])) return c.args[0];
        if (c.name == "__isolated" && holdsText(c.args[0])) return own(c.args[0]);
        if (c.name == "__temporary" || c.name == "__temporaryUnlessReturned" || c.name == "__alloc" || c.name == "sharedOf" || c.name == "uniqueOf" ||
            c.name == "syncSharedOf" || builtin(e, "sharedOf") || builtin(e, "uniqueOf") || builtin(e, "syncSharedOf")) {
            c.args[0] = keeping(c.args[0]);
        } else if (c.name == "__derefAssign") {
            c.args[1] = keeping(c.args[1]);
        } else if (prints(e)) {
            std::vector<bool> shaken = shaking(e.args);
            for (size_t i = 0; i < c.args.size(); i++) c.args[i] = irIs<IrTypeString>(typeOf(c.args[i])) ? joined(c.args[i], shaken[i]) : lent(c.args[i], shaken[i]);
        } else if (looks(e)) {
            std::vector<bool> shaken = shaking(e.args, c.name.compare(0, 10, "__witness_") == 0);
            for (size_t i = 0; i < c.args.size(); i++) c.args[i] = lent(c.args[i], shaken[i]);
        }
        return make(arena, std::move(c));
    }

    IrExpr rewritten(const IrExprMethodCall& e) {
        IrExprMethodCall c = e;
        c.target = expr(e.target);
        c.args = all(e.args);
        IrType target = typeOf(e.target);
        bool array = irIs<IrTypeArray>(target);
        if (array || irIs<IrTypeSet>(target) || irIs<IrTypeMap>(target)) {
            bool keeps = c.name == "add" || c.name == "insert" || c.name == "put";
            for (IrExpr& a : c.args) a = keeps ? keeping(a) : lent(a, false);
            c.givesText = array && isText(c.type) && (c.name == "removeAt" || c.name == "removeFirst" || c.name == "removeLast" || c.name == "pop");
            return make(arena, std::move(c));
        }
        const IrSpecMethod* member = memberOf(e.target, e.name);
        c.givesText = member && !member->lendsResult && (isText(c.type) || isErased(c.type));
        std::vector<std::string> known = implementers(e.target, e.name);
        bool quietly = !known.empty() && std::all_of(known.begin(), known.end(), [&](const std::string& f) { return quiet.contains(f); });
        std::vector<bool> shaken = shaking(e.args, !quietly);
        for (size_t i = 0; i < c.args.size(); i++) {
            if (!holdsText(c.args[i]) || (member && member->placeParams.contains((int32_t)i))) continue;
            bool erased = member && i < member->paramTypes.size() && !isText(member->paramTypes[i]);
            if (!(erased && handed(e.args[i]))) c.args[i] = lent(c.args[i], shaken[i]);
        }
        return make(arena, std::move(c));
    }

    /** What stands for [e] once its text has its owners; none for an expression only made of others. */
    IrExpr instead(const IrExpr& e) {
        switch (e.kind()) {
            case IrExprKind::Call: return rewritten(cast<IrExprCall>(e));
            case IrExprKind::MethodCall: return rewritten(cast<IrExprMethodCall>(e));
            case IrExprKind::Binary: {
                IrExprBinary c = cast<IrExprBinary>(e);
                bool shaken = !Quiet{*this}.expr(c.right);
                c.left = expr(c.left);
                c.right = expr(c.right);
                if (scalar(c.type) || (buildsText(e) && c.op == IrBinaryOp::MUL)) {
                    c.left = lent(c.left, shaken);
                    c.right = lent(c.right, false);
                } else if (buildsText(e)) {
                    c.left = joined(c.left, shaken);
                    c.right = joined(c.right, false);
                }
                return make(arena, std::move(c));
            }
            case IrExprKind::StringTemplate: {
                // No text is ever written to: `"${name}"` is `name`.
                if (const IrExpr* alone = textAlone(e)) return expr(*alone);
                IrExprStringTemplate c = cast<IrExprStringTemplate>(e);
                bool shaken = false;
                for (size_t i = c.parts.size(); i-- > 0;) {
                    IrTemplatePart& p = c.parts[i];
                    if (p.isLiteral) continue;
                    bool quietly = Quiet{*this}.expr(p.expr) && Quiet::shown(typeOf(p.expr));
                    p.expr = expr(p.expr);
                    if (c.parts.size() > 1) p.expr = joined(p.expr, shaken);
                    shaken = shaken || !quietly;
                }
                return make(arena, std::move(c));
            }
            case IrExprKind::Member: {
                IrExprMember c = cast<IrExprMember>(e);
                const IrSpecMethod* property = memberOf(c.target, c.name);
                c.target = expr(c.target);
                if (scalar(c.type)) c.target = lent(c.target, false);
                c.givesText = property && !property->lendsResult && (isText(c.type) || isErased(c.type));
                IrExpr target = c.target;
                bool gives = c.givesText;
                IrExpr read = make(arena, std::move(c));
                return gives ? read : readFrom(target, read);
            }
            case IrExprKind::Index: {
                IrExprIndex c = cast<IrExprIndex>(e);
                c.target = expr(c.target);
                c.index = lent(expr(c.index), false);
                if (scalar(c.type)) c.target = lent(c.target, false);
                IrExpr target = c.target;
                return readFrom(target, make(arena, std::move(c)));
            }
            case IrExprKind::TupleAccess: {
                IrExprTupleAccess c = cast<IrExprTupleAccess>(e);
                c.target = expr(c.target);
                IrExpr target = c.target;
                return readFrom(target, make(arena, std::move(c)));
            }
            case IrExprKind::StructCtor: {
                IrExprStructCtor c = cast<IrExprStructCtor>(e);
                c.args = all(c.args);
                for (size_t i = 0; i < c.args.size(); i++) {
                    if (holdsText(c.args[i]) && !borrowedPart(c, i)) c.args[i] = own(c.args[i]);
                }
                return make(arena, std::move(c));
            }
            case IrExprKind::ArrayLiteral: {
                IrExprArrayLiteral c = cast<IrExprArrayLiteral>(e);
                c.elements = allKept(c.elements);
                return make(arena, std::move(c));
            }
            case IrExprKind::SetLit: {
                IrExprSetLit c = cast<IrExprSetLit>(e);
                c.elements = allKept(c.elements);
                return make(arena, std::move(c));
            }
            case IrExprKind::VariantLit: {
                IrExprVariantLit c = cast<IrExprVariantLit>(e);
                c.elements = allKept(c.elements);
                return make(arena, std::move(c));
            }
            case IrExprKind::MapLit: {
                IrExprMapLit c = cast<IrExprMapLit>(e);
                for (auto& [key, value] : c.entries) {
                    key = keeping(expr(key));
                    value = keeping(expr(value));
                }
                return make(arena, std::move(c));
            }
            case IrExprKind::TupleLit: {
                IrExprTupleLit c = cast<IrExprTupleLit>(e);
                c.elements = all(c.elements);
                for (size_t i = 0; i < c.elements.size() && i < IrExprTupleLit::MOST_OWNED; i++) {
                    if (!holdsText(c.elements[i])) continue;
                    c.elements[i] = own(c.elements[i]);
                    c.own(i);
                }
                return make(arena, std::move(c));
            }
            case IrExprKind::Lambda: return lambda(cast<IrExprLambda>(e), false);
            default: return IrExpr{};
        }
    }

    IrExpr expr(const IrExpr& e) {
        if (!e) return e;
        Rewriter rewriter{arena, [this](const IrExpr& inner) { return instead(inner); }, {}, {}, {}, true};
        IrExpr out = rewriter.expr(e);
        if (rewriter.refused) AZORA_UNREACHABLE();
        return out;
    }

    /** A closure, with an owner for each text it copies. [task]: its code runs once, on its own, and lets go of them. */
    IrExpr lambda(const IrExprLambda& e, bool task) {
        IrExprLambda c = e;
        for (auto& [_, value] : c.captureInitializers) value = keeping(expr(value));
        OrderedSet<std::string> mentioned = IrOptimizer().referencedNames(c.body);
        for (const IrParam& p : c.params) mentioned.remove(p.first);
        std::vector<IrStmt> before;
        for (const std::string& name : mentioned) {
            const Name* found = find(name);
            if (!found || !found->text || c.allCapturesByRef || c.byRefCaptures.contains(name)) continue;
            IrExpr place = make(arena, IrExprVar{name, found->type});
            if (!c.captureInitializers.contains(name)) c.captureInitializers.set(name, kept(place));
            if (task) before.push_back(make(arena, IrStmtDefer{{freeing(place)}}));
        }
        OrderedSet<int32_t> places;
        if (const IrTypeFunction* type = irAs<IrTypeFunction>(c.type)) {
            for (int32_t i : type->exclusive) places.add(i);
            for (int32_t i : type->shared) places.add(i);
        }
        c.body = body(c.params, places, c.body, false);
        c.body.insert(c.body.begin(), before.begin(), before.end());
        return make(arena, std::move(c));
    }

    /** The code of a function or a closure. [places]: the parameters that show the caller's own. [lending]: its results stay where they are. */
    Stmts body(const std::vector<IrParam>& params, const OrderedSet<int32_t>& places, const Stmts& stmts, bool lending) {
        size_t outer = names.size();
        size_t outerCaptured = std::exchange(captured, outer);
        bool outerLends = std::exchange(lends, lending);
        int32_t outerDeferring = std::exchange(deferring, 0);
        std::vector<Walk> outerLoops = std::exchange(loops, {});
        for (size_t i = 0; i < params.size(); i++) {
            if (places.contains((int32_t)i)) declarePlace(params[i].first, params[i].second);
            else declare(params[i].first, params[i].second);
        }
        Stmts out = block(stmts);
        names.resize(outer);
        captured = outerCaptured;
        lends = outerLends;
        deferring = outerDeferring;
        loops = std::move(outerLoops);
        return out;
    }

    /** A fresh name for a text the pass holds itself. */
    std::string fresh(const char* what) { return std::string("__text_") + what + "_" + std::to_string(temporary++); }

    /** [stmts], freeing the text of each local that owns one when it ends. */
    Stmts block(const Stmts& stmts) {
        size_t outer = names.size();
        Stmts out;
        for (size_t at = 0; at < stmts.size(); at++) written(stmts, at, out);
        if (!leaves(stmts)) freeFrom(outer, out);
        names.resize(outer);
        return out;
    }

    /** Whether nothing after [stmts] runs. */
    static bool leaves(const Stmts& stmts) {
        return !stmts.empty() && (is<IrStmtReturn>(stmts.back()) || is<IrStmtThrow>(stmts.back()) || is<IrStmtBreak>(stmts.back()) || is<IrStmtContinue>(stmts.back()));
    }

    /**
     * Frees the text of each local declared since there were [outer] names that has
     * an owner of its own, last one first. One a `defer` looks at stays until the
     * function ends, as the `defer` runs then.
     */
    void freeFrom(size_t outer, Stmts& out) {
        for (size_t i = names.size(); i-- > outer;) {
            if (names[i].owned && !delayed.contains(names[i].name)) out.push_back(freeing(make(arena, IrExprVar{names[i].name, names[i].type})));
        }
    }

    /**
     * Declares the local [name], which has an owner of its text: its block lets go
     * of it where it ends, and so does each `break` and `continue` out of it. What
     * ends the whole function in the rest of the block, [rest], runs its `defer`s.
     */
    void declareOwner(const std::string& name, const IrType& type, bool rest, Stmts& out) {
        declare(name, type, true, true);
        bool later = delayed.contains(name);
        if (deferring == 0 && (rest || later)) out.push_back(make(arena, IrStmtDefer{{freeing(make(arena, IrExprVar{name, type}))}, false, false, !later}));
    }

    /** Whether some of [stmts], from [at] on, may end the function: a `return`, or something that may fail. */
    bool endsFunction(const Stmts& stmts, size_t at = 0) const {
        bool found = false;
        std::function<void(const IrExpr&)> look = [&](const IrExpr& e) {
            if (found || !e) return;
            const IrExprCall* c = as<IrExprCall>(e);
            const IrFunction* const* called = c ? functions.get(c->name) : nullptr;
            // A closure may fail, and so may whoever implements a spec.
            found = (c && (c->receiver || shared.contains(c->name) || (called && (*called)->isFailable))) || is<IrExprMethodCall>(e) || is<IrExprAwait>(e);
            if (!found) eachPart(e, look);
        };
        for (size_t i = at; i < stmts.size() && !found; i++) {
            if (is<IrStmtReturn>(stmts[i]) || is<IrStmtThrow>(stmts[i])) return true;
            eachExpr(stmts[i], look);
            eachBlock(stmts[i], [&](const Stmts& body) { found = found || endsFunction(body); });
        }
        return found;
    }

    /** A loop being written: its label, and how many names there were where its body begins. */
    struct Walk {
        std::optional<std::string> label;
        size_t outer = 0;
    };
    std::vector<Walk> loops;

    /** Frees what goes with the body of the loop a `break` or `continue` to [label] leaves. */
    void leaveLoop(const std::optional<std::string>& label, Stmts& out) {
        for (size_t i = loops.size(); i-- > 0;) {
            if (!label || loops[i].label == label) return freeFrom(loops[i].outer, out);
        }
    }

    std::optional<Stmts> block(const std::optional<Stmts>& stmts) {
        if (!stmts) return std::nullopt;
        return block(*stmts);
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

    void declared(const Local& local, const Stmts& stmts, size_t at, Stmts& out) {
        IrExpr value = expr(local.initializer);
        // A value a type parameter is known to be, where the code of a function was written in place of its call.
        bool text = isText(local.type) || (isErased(local.type) && value && holdsText(value) && !handed(local.initializer));
        if (!text || !value) {
            out.push_back(startingWith(stmts[at], value));
            declare(local.name, local.type, false, false, local.deferred);
            return;
        }
        if (local.deferred) {
            out.push_back(startingWith(stmts[at], own(value)));
            // One that nothing read has no text to let go of.
            if (local.lazy) declareOwner(local.name, local.type, endsFunction(stmts, at + 1), out);
            else declare(local.name, local.type, true, false, true);
            return;
        }
        // A text that is someone's needs no owner here if nothing lets go of it while the local is in use.
        bool borrows = !assigned.contains(local.name) && !builds(value) && (loose(value) || lasting(value) || Quiet{*this}.all(stmts, at + 1));
        out.push_back(startingWith(stmts[at], borrows ? value : own(value)));
        if (borrows) declare(local.name, local.type, true, false);
        else declareOwner(local.name, local.type, endsFunction(stmts, at + 1), out);
    }

    /** What a `return` answers with: an owned local's text is given away, and any other gets an owner more. */
    IrExpr answered(const IrExpr& value) {
        const IrExprVar* v = variable(value);
        const Name* name = v ? find(v->name) : nullptr;
        bool here = name && (size_t)(name - names.data()) >= captured;
        if (!here || !name->owned || delayed.contains(v->name) || escaped.contains(v->name)) return own(value);
        std::function<IrExpr(const IrExpr&)> taken = [&](const IrExpr& e) -> IrExpr {
            const IrExprNumCast* seen = as<IrExprNumCast>(e);
            if (!seen) return call("__take", e, typeOf(e), true);
            IrExprNumCast c = *seen;
            c.value = taken(c.value);
            return make(arena, std::move(c));
        };
        return taken(value);
    }

    /** [body] of a loop or a `when` branch, whose [bound] texts are read from a place that may let go of them before it is done with them. */
    Stmts holding(const std::vector<std::pair<std::string, IrType>>& bound, const OrderedMap<std::string, std::string>& renamed, const Stmts& body) {
        Stmts out;
        for (const auto& [name, type] : bound) {
            const std::string* other = renamed.get(name);
            if (!other) continue;
            IrExpr shown = make(arena, IrExprVar{*other, type});
            if (assigned.contains(name)) out.push_back(make(arena, IrStmtVarDecl{name, type, shown}));
            else out.push_back(make(arena, IrStmtFinDecl{name, type, shown}));
        }
        out.insert(out.end(), body.begin(), body.end());
        return out;
    }

    /** Whether [body] may let go of a text while [name], bound to one, is in use. */
    bool shakes(const Stmts& body, const std::string& name) { return assigned.contains(name) || !Quiet{*this}.all(body); }

    void written(const Stmts& stmts, size_t at, Stmts& out) {
        const IrStmt& stmt = stmts[at];
        if (std::optional<Local> local = localOf(stmt)) return declared(*local, stmts, at, out);
        auto body = [&](auto c) {
            c.body = block(c.body);
            out.push_back(make(arena, std::move(c)));
        };
        auto loop = [&](auto c) {
            loops.push_back({c.label, names.size()});
            body(std::move(c));
            loops.pop_back();
        };
        switch (stmt.kind()) {
            case IrStmtKind::Assignment: {
                IrStmtAssignment c = cast<IrStmtAssignment>(stmt);
                const Name* name = find(c.name);
                const IrType* global = name ? nullptr : globals.get(c.name);
                bool text = name ? name->text : global && isText(*global);
                c.value = expr(c.value);
                if (!text) {
                    out.push_back(make(arena, std::move(c)));
                    return;
                }
                c.value = keeping(c.value);
                if (name ? name->late : late.contains(c.name)) {
                    out.push_back(make(arena, std::move(c)));
                    return;
                }
                // The new text may be made from the old one, and making it may fail.
                std::string next = fresh("next");
                IrType type = name ? name->type : *global;
                out.push_back(make(arena, IrStmtFinDecl{next, type, c.value}));
                out.push_back(freeing(make(arena, IrExprVar{c.name, type})));
                c.value = make(arena, IrExprVar{next, type});
                out.push_back(make(arena, std::move(c)));
                return;
            }
            case IrStmtKind::MemberAssign: {
                IrStmtMemberAssign c = cast<IrStmtMemberAssign>(stmt);
                bool owns = ownsField(typeOf(c.target), c.name);
                c.target = expr(c.target);
                c.value = expr(c.value);
                if (owns) c.value = keeping(c.value);
                out.push_back(make(arena, std::move(c)));
                return;
            }
            case IrStmtKind::IndexAssign: {
                IrStmtIndexAssign c = cast<IrStmtIndexAssign>(stmt);
                c.target = expr(c.target);
                c.index = keeping(expr(c.index));
                c.value = keeping(expr(c.value));
                out.push_back(make(arena, std::move(c)));
                return;
            }
            case IrStmtKind::Exchange: {
                IrStmtExchange c = cast<IrStmtExchange>(stmt);
                c.left = expr(c.left);
                c.right = expr(c.right);
                out.push_back(make(arena, std::move(c)));
                return;
            }
            case IrStmtKind::Return: {
                IrStmtReturn c = cast<IrStmtReturn>(stmt);
                c.value = expr(c.value);
                if (c.value && holdsText(c.value) && !lends) c.value = answered(c.value);
                out.push_back(make(arena, std::move(c)));
                return;
            }
            case IrStmtKind::ExprStmt: {
                IrStmtExprStmt c = cast<IrStmtExprStmt>(stmt);
                c.expr = expr(c.expr);
                if (isText(c.expr) && builds(c.expr)) out.push_back(freeing(own(c.expr)));
                else out.push_back(make(arena, std::move(c)));
                return;
            }
            case IrStmtKind::Throw: out.push_back(make(arena, IrStmtThrow{keeping(expr(cast<IrStmtThrow>(stmt).value))})); return;
            case IrStmtKind::Yield: out.push_back(make(arena, IrStmtYield{keeping(expr(cast<IrStmtYield>(stmt).value))})); return;
            case IrStmtKind::Assert: out.push_back(make(arena, IrStmtAssert{expr(cast<IrStmtAssert>(stmt).condition), expr(cast<IrStmtAssert>(stmt).message)})); return;
            case IrStmtKind::Trace: {
                IrStmtTrace c = cast<IrStmtTrace>(stmt);
                c.level = expr(c.level);
                c.message = joined(expr(c.message), false);
                c.displayLevel = expr(c.displayLevel);
                out.push_back(make(arena, std::move(c)));
                return;
            }
            case IrStmtKind::Scope: return body(cast<IrStmtScope>(stmt));
            case IrStmtKind::Loop: return loop(cast<IrStmtLoop>(stmt));
            case IrStmtKind::Break:
                leaveLoop(cast<IrStmtBreak>(stmt).label, out);
                out.push_back(stmt);
                return;
            case IrStmtKind::Continue:
                leaveLoop(cast<IrStmtContinue>(stmt).label, out);
                out.push_back(stmt);
                return;
            case IrStmtKind::While: {
                IrStmtWhile c = cast<IrStmtWhile>(stmt);
                c.condition = expr(c.condition);
                return loop(std::move(c));
            }
            case IrStmtKind::If: {
                IrStmtIf c = cast<IrStmtIf>(stmt);
                c.condition = expr(c.condition);
                c.thenBranch = block(c.thenBranch);
                c.elseBranch = block(c.elseBranch);
                out.push_back(make(arena, std::move(c)));
                return;
            }
            case IrStmtKind::For: {
                IrStmtFor c = cast<IrStmtFor>(stmt);
                c.start = expr(c.start);
                c.end = expr(c.end);
                c.step = expr(c.step);
                size_t outer = names.size();
                declare(c.counter, IrTypes::intType());
                if (c.indexName) declare(*c.indexName, IrTypes::intType());
                loop(std::move(c));
                names.resize(outer);
                return;
            }
            case IrStmtKind::ForEach: {
                IrStmtForEach c = cast<IrStmtForEach>(stmt);
                IrType over = typeOf(c.iterable);
                const IrTypeArray* array = irAs<IrTypeArray>(over);
                const IrTypeSet* set = irAs<IrTypeSet>(over);
                IrType element = array ? array->element : set ? set->element : IrTypes::any();
                OrderedMap<std::string, std::string> renamed;
                if (isText(element) && (assigned.contains(c.elem) || (!c.ownsIterable && shakes(c.body, c.elem)))) {
                    renamed.set(c.elem, fresh("each"));
                    c.body = holding({{c.elem, element}}, renamed, c.body);
                    c.elem = *renamed.get(c.elem);
                }
                c.iterable = expr(c.iterable);
                size_t outer = names.size();
                if (renamed.empty()) declare(c.elem, element);
                else declarePlace(c.elem, element);
                if (c.indexName) declare(*c.indexName, IrTypes::intType());
                loop(std::move(c));
                names.resize(outer);
                return;
            }
            case IrStmtKind::When: return when(cast<IrStmtWhen>(stmt), out);
            case IrStmtKind::Try: {
                IrStmtTry c = cast<IrStmtTry>(stmt);
                c.body = block(c.body);
                size_t outer = names.size();
                if (c.catchName) declare(*c.catchName, IrTypes::any());
                c.catchBody = block(c.catchBody);
                names.resize(outer);
                out.push_back(make(arena, std::move(c)));
                return;
            }
            case IrStmtKind::Defer: {
                deferring++;
                std::vector<Walk> around = std::exchange(loops, {});
                body(cast<IrStmtDefer>(stmt));
                loops = std::move(around);
                deferring--;
                return;
            }
            case IrStmtKind::Effect: {
                IrStmtEffect c = cast<IrStmtEffect>(stmt);
                c.condition = expr(c.condition);
                return body(std::move(c));
            }
            default: out.push_back(stmt); return;
        }
    }

    void when(IrStmtWhen c, Stmts& out) {
        bool text = isText(c.scrutinee);
        std::vector<IrExpr> patterns;
        for (const IrWhenBranch& b : c.branches) patterns.insert(patterns.end(), b.patterns.begin(), b.patterns.end());
        bool shaken = std::any_of(patterns.begin(), patterns.end(), [&](const IrExpr& p) { return !Quiet{*this}.expr(p); });
        c.scrutinee = expr(c.scrutinee);
        // What a `when` looks at has a name to be freed by.
        bool named = text && (builds(c.scrutinee) || (shaken && !stable(c.scrutinee)));
        size_t around = names.size();
        Stmts inner;
        if (named) {
            std::string name = fresh("when");
            IrType type = typeOf(c.scrutinee);
            bool ends = std::any_of(c.branches.begin(), c.branches.end(), [&](const IrWhenBranch& b) { return endsFunction(b.body); });
            for (const IrExpr& p : patterns) ends = ends || endsFunction({make(arena, IrStmtExprStmt{p})});
            inner.push_back(make(arena, IrStmtFinDecl{name, type, own(c.scrutinee)}));
            declareOwner(name, type, ends || (c.elseBranch && endsFunction(*c.elseBranch)), inner);
            c.scrutinee = make(arena, IrExprVar{name, type});
        }
        for (IrWhenBranch& b : c.branches) {
            std::vector<std::pair<std::string, IrType>> bound;
            OrderedMap<std::string, std::string> renamed;
            std::vector<std::pair<std::string, IrType>> others;
            for (IrExpr& p : b.patterns) {
                const IrExprSlotPattern* slot = as<IrExprSlotPattern>(p);
                if (!slot) {
                    p = expr(p);
                    if (isText(p) && builds(p)) p = own(p);
                    continue;
                }
                IrExprSlotPattern shown = *slot;
                for (size_t i = 0; i < shown.bindings.size(); i++) {
                    std::string& name = shown.bindings[i];
                    IrType type = i < shown.bindingTypes.size() ? shown.bindingTypes[i] : IrTypes::any();
                    if (!isText(type)) {
                        others.emplace_back(name, type);
                        continue;
                    }
                    bool known = std::any_of(bound.begin(), bound.end(), [&](const auto& b2) { return b2.first == name; });
                    if (!known) bound.emplace_back(name, type);
                    if (!renamed.contains(name) && shakes(b.body, name)) renamed.set(name, fresh("bound"));
                    if (const std::string* other = renamed.get(name)) name = *other;
                }
                p = make(arena, std::move(shown));
            }
            size_t outer = names.size();
            for (const auto& [name, type] : others) declare(name, type);
            for (const auto& [name, type] : bound) {
                if (const std::string* other = renamed.get(name)) declarePlace(*other, type);
                else declare(name, type);
            }
            b.body = block(renamed.empty() ? b.body : holding(bound, renamed, b.body));
            names.resize(outer);
        }
        c.elseBranch = block(c.elseBranch);
        if (!named) {
            out.push_back(make(arena, std::move(c)));
            return;
        }
        inner.push_back(make(arena, std::move(c)));
        freeFrom(around, inner);
        names.resize(around);
        out.push_back(make(arena, IrStmtScope{std::move(inner)}));
    }

    /** The code of [f], or of a test, which has no parameters. */
    Stmts whole(const std::vector<IrParam>& params, const OrderedSet<int32_t>& places, const Stmts& stmts, bool lending) {
        assigned = {};
        escaped = {};
        delayed = {};
        names.clear();
        captured = 0;
        findAssigned(stmts, false, false);
        return body(params, places, stmts, lending);
    }

    void write(IrTopLevel& item) {
        if (const IrTopLevelFunc* f = as<IrTopLevelFunc>(item)) {
            if (f->function.body.empty()) return;
            IrTopLevelFunc c = *f;
            c.function.body = whole(c.function.params, c.function.refParams, c.function.body, c.function.lendsResult);
            if (c.function.isTask && c.function.name != "main") {
                // Its arguments were given to it: the call may have returned long ago.
                Stmts freed;
                for (const IrParam& p : c.function.params) {
                    if (isText(p.second)) freed.push_back(make(arena, IrStmtDefer{{freeing(make(arena, IrExprVar{p.first, p.second}))}}));
                }
                c.function.body.insert(c.function.body.begin(), freed.begin(), freed.end());
            }
            item = make(arena, std::move(c));
        } else if (const IrTopLevelTest* t = as<IrTopLevelTest>(item)) {
            IrTopLevelTest c = *t;
            c.body = whole({}, {}, c.body, false);
            item = make(arena, std::move(c));
        } else if (const IrTopLevelGlobal* g = as<IrTopLevelGlobal>(item)) {
            std::optional<Local> local = localOf(g->stmt);
            if (!local || !local->initializer) return;
            assigned = {};
            escaped = {};
            delayed = {};
            names.clear();
            captured = 0;
            findAssigned({g->stmt}, false, false);
            IrTopLevelGlobal c = *g;
            c.stmt = startingWith(c.stmt, keeping(expr(local->initializer)));
            item = make(arena, std::move(c));
        }
    }
};

}  // namespace

bool isText(const IrType& type) { return irIs<IrTypeString>(present(type)); }

bool isText(const IrExpr& expr) { return isText(typeOf(expr)); }

bool holdsText(const IrExpr& expr) {
    if (isText(expr)) return true;
    const IrExprNumCast* seen = as<IrExprNumCast>(expr);
    return seen && isErased(seen->type) && holdsText(seen->value);
}

bool buildsText(const IrExpr& expr) {
    if (const IrExprStringTemplate* t = as<IrExprStringTemplate>(expr)) {
        if (t->parts.size() != 1) return t->parts.size() > 1;
        // Alone, a number or a character is converted; a string is handed back as it is.
        const IrTemplatePart& only = t->parts[0];
        return !only.isLiteral && scalar(typeOf(only.expr)) && !irIs<IrTypeBool>(typeOf(only.expr));
    }
    if (const IrExprCall* c = as<IrExprCall>(expr)) return !c->receiver && (c->name == Intrinsics::SIMD_TEXT || c->name == COPY_TEXT);
    const IrExprBinary* b = as<IrExprBinary>(expr);
    if (!b || !irIs<IrTypeString>(b->type)) return false;
    IrType left = typeOf(b->left);
    IrType right = typeOf(b->right);
    if (irIs<IrTypeAny>(left) || irIs<IrTypeAny>(right)) return false;
    if (b->op == IrBinaryOp::ADD) return irIs<IrTypeString>(left) || irIs<IrTypeString>(right);
    return b->op == IrBinaryOp::MUL && ((irIs<IrTypeString>(left) && irEquals(right, IrTypes::intType())) ||
                                        (irEquals(left, IrTypes::intType()) && irIs<IrTypeString>(right)));
}

bool looseText(const IrExpr& expr) { return loose(expr) && builds(expr); }

Lowered lower(Arena& arena, const IrProgram& program, const Facts& given, bool open) {
    Pass pass{arena, given, open};
    Lowered out{program, {}};
    for (const IrTopLevel& item : out.program.items) {
        if (const IrTopLevelExtern* e = as<IrTopLevelExtern>(item); e && e->foreign) pass.foreign.set(e->name, irIs<IrTypeString>(e->returnType));
        if (const IrTopLevelStruct* s = as<IrTopLevelStruct>(item)) pass.packs.set(s->name, s);
        const IrTopLevelGlobal* g = as<IrTopLevelGlobal>(item);
        std::optional<Local> local = g ? localOf(g->stmt) : std::nullopt;
        if (!local) continue;
        pass.globals.set(local->name, local->type);
        if (local->deferred) pass.late.add(local->name);
    }
    for (const IrFunction* f : out.program.functions()) {
        if (pass.functions.contains(f->name)) pass.shared.add(f->name);
        pass.functions.set(f->name, f);
    }
    for (const IrSpecTable& table : out.program.specTables) pass.specs.set(table.specName, &table);
    for (const IrVariantShape& shape : out.program.variants) pass.variants.set(shape.name, &shape);
    pass.findQuiet();
    out.facts = Facts{pass.quiet};
    for (IrTopLevel& item : out.program.items) pass.write(item);
    return out;
}

}  // namespace TextCleanup
}  // namespace azora
