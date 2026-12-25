// The expansion of one call that is given an `inline` block (see inline_expansion.h).
#include "semantic/inline_expansion.h"

#include "frontend/ast_rewriter.h"
#include "frontend/local_names.h"
#include "semantic/member_types.h"

namespace azora {
namespace InlineCallables {

bool isInlineParam(const Param& p) {
    const TypeRefFunction* f = as<TypeRefFunction>(p.type);
    return f && f->isInline;
}

/** Every name [e] reads, and every function it calls by its bare name. */
static std::unordered_set<std::string> mentionedIn(Arena& arena, const Expr& e) {
    std::unordered_set<std::string> names;
    AstRewriter walk(arena);
    walk.onExpr = [&](AstRewriter& w, const Expr& inner) {
        if (const ExprIdentifier* id = as<ExprIdentifier>(inner)) names.insert(id->name);
        else if (const ExprCall* call = as<ExprCall>(inner)) names.insert(call->callee);
        return w.baseExpr(inner);
    };
    walk.expr(e);
    return names;
}

BodyNames BodyNames::of(Arena& arena, const std::vector<Stmt>& body) {
    BodyNames names;
    for (const std::string& name : localNamesDeclaredIn(body)) names.declared.insert(name);
    AstRewriter walk(arena);
    walk.onStmt = [&](AstRewriter& w, const Stmt& s) {
        if (const StmtAssignment* assigned = as<StmtAssignment>(s)) names.mentioned.insert(assigned->name);
        if (const StmtFinDecl* held = as<StmtFinDecl>(s)) names.fixed.insert(held->name);
        if (const StmtWhen* when = as<StmtWhen>(s)) {
            for (const WhenBranch& branch : when->branches) {
                for (const Expr& pattern : branch.patterns) {
                    for (const std::string& name : mentionedIn(arena, pattern)) names.declared.insert(name);
                }
            }
        }
        return w.baseStmt(s);
    };
    walk.onExpr = [&](AstRewriter& w, const Expr& e) {
        if (const ExprIdentifier* id = as<ExprIdentifier>(e)) names.mentioned.insert(id->name);
        else if (const ExprCall* call = as<ExprCall>(e)) names.mentioned.insert(call->callee);
        else if (const ExprLambda* lambda = as<ExprLambda>(e)) {
            names.makesClosures = true;
            for (const Param& p : lambda->params) names.declared.insert(p.name);
            for (const std::string& name : localNamesDeclaredIn(lambda->body)) names.declared.insert(name);
        } else if (is<ExprUpperScopeAccess>(e)) {
            names.countsScopes = true;
        }
        return w.baseExpr(e);
    };
    walk.stmts(body);
    return names;
}

namespace {

bool intersects(const std::unordered_set<std::string>& a, const std::unordered_set<std::string>& b) {
    const auto& small = a.size() <= b.size() ? a : b;
    const auto& large = a.size() <= b.size() ? b : a;
    for (const std::string& name : small) {
        if (large.count(name)) return true;
    }
    return false;
}

/** What [call] calls by name: a function, or a closure that hides one (see TypeResolver::resolveFunctionCall). */
const std::string& calledName(const ExprCall& call) {
    const ExprIdentifier* value = as<ExprIdentifier>(call.receiver);
    return value ? value->name : call.callee;
}

bool isBorrowed(const Param& p) { return p.modifier != ParamModifier::NONE || is<TypeRefReference>(p.type); }

/** Whether a value of [type] is converted on its way in: a number to its width, a value to an optional or a spec. */
bool convertsArguments(const SymbolTable& table, const IrType& type) {
    if (!type) return false;
    if (const IrTypeNamed* named = irAs<IrTypeNamed>(type)) return table.lookupSpec(named->name) != nullptr;
    return IrTypes::isNumeric(type) || irIs<IrTypeNullable>(type);
}

struct Expansion {
    Arena& arena;
    SymbolTable& table;
    const FuncDecl& callee;
    const BodyNames& names;
    const InlineCall& call;
    EnclosingFunction& enclosing;
    const std::unordered_set<std::string>& properties;

    std::string prefix;
    /** The member's own names, each as it is spelled in the expansion. */
    OrderedMap<std::string, std::string> renamed;
    /** Names that stand for a place of the caller's. */
    OrderedMap<std::string, Expr> places;
    OrderedMap<std::string, const ExprLambda*> blocks;
    OrderedMap<std::string, std::string> labels;
    std::string leaveCall;
    int32_t blockRuns = 0;
    bool leavesCall = false;
    bool possible = true;

    // -- Building -----------------------------------------------------------

    Expr name(const std::string& spelled) { return make(arena, ExprIdentifier{spelled, call.line, call.column}); }

    Stmt bind(const std::string& spelled, TypeAnnotation type, const Expr& value) {
        return make(arena, StmtLetDecl{spelled, type, value, call.line, call.column});
    }

    Stmt leave(const std::string& label) {
        StmtBreak s;
        s.label = label;
        s.line = call.line;
        s.column = call.column;
        return make(arena, std::move(s));
    }

    Stmt block(std::vector<Stmt> body) {
        StmtScope s;
        s.body = std::move(body);
        s.line = call.line;
        s.column = call.column;
        return make(arena, std::move(s));
    }

    /** [body] run once, where [label] can leave it. */
    Stmt leavable(std::vector<Stmt> body, const std::string& label) {
        if (body.empty() || !is<StmtBreak>(body.back())) body.push_back(leave(label));
        StmtLoop s;
        s.body = std::move(body);
        s.line = call.line;
        s.column = call.column;
        s.label = label;
        return make(arena, std::move(s));
    }

    // -- What an argument is ------------------------------------------------

    /** Whether reading [e] again gives the same place and does nothing else. */
    bool isPlace(const Expr& e) {
        if (is<ExprIdentifier>(e)) return true;
        if (const ExprGrouping* g = as<ExprGrouping>(e)) return isPlace(g->expr);
        if (const ExprTupleAccess* t = as<ExprTupleAccess>(e)) return isPlace(t->target);
        if (const ExprMember* m = as<ExprMember>(e)) return !properties.count(m->name) && isPlace(m->target);
        if (const ExprIndex* i = as<ExprIndex>(e)) return isPlace(i->target) && (is<ExprIntLiteral>(i->index) || isPlace(i->index));
        return false;
    }

    /** What a borrow wraps: `x.!` and `x.&` lend the place `x`. */
    static Expr lent(const Expr& e) {
        const ExprIsolated* borrow = as<ExprIsolated>(e);
        return borrow && borrow->op != OwnershipOp::TAKE && borrow->op != OwnershipOp::LEND ? borrow->value : e;
    }

    static bool isCall(const Expr& e) {
        if (const ExprGrouping* g = as<ExprGrouping>(e)) return isCall(g->expr);
        return is<ExprCall>(e) || is<ExprMethodCall>(e);
    }

    // -- The member's body --------------------------------------------------

    /** What the resolver decided for [from] holds for its copy [to]. */
    void carry(const Expr& from, const Expr& to) {
        if (const ExprIfExpr* choice = as<ExprIfExpr>(from)) {
            if (IrType spec = table.lookupBranchSpec(*choice)) table.defineBranchSpec(cast<ExprIfExpr>(to), spec);
        } else if (is<ExprRange>(from)) {
            if (TypeRef bounds = table.lookupRangeBounds(from)) table.defineRangeBounds(to, bounds);
            if (TypeRef stride = table.lookupWalkStride(from)) table.defineWalkStride(to, stride);
        }
    }

    Expr memberExpr(AstRewriter& rw, const Expr& e) {
        if (const ExprIdentifier* id = as<ExprIdentifier>(e)) {
            // A block is only ever called, as a statement of its own.
            if (blocks.contains(id->name)) possible = false;
            if (const Expr* place = places.get(id->name)) return *place;
            if (const std::string* own = renamed.get(id->name)) {
                ExprIdentifier c = *id;
                c.name = *own;
                return make(arena, std::move(c));
            }
            return e;
        }
        Expr copy = rw.baseExpr(e);
        if (const ExprCall* called = as<ExprCall>(e)) {
            if (blocks.contains(called->callee)) possible = false;
            if (const std::string* own = renamed.get(called->callee); own && !called->receiver) {
                ExprCall c = cast<ExprCall>(copy);
                c.callee = *own;
                copy = make(arena, std::move(c));
            }
        }
        carry(e, copy);
        return copy;
    }

    std::string own(const std::string& declared) {
        const std::string* found = renamed.get(declared);
        return found ? *found : declared;
    }

    template <typename Loop>
    Stmt renamedLoop(AstRewriter& rw, const Stmt& s) {
        Loop c = cast<Loop>(s);
        if (c.label) labels.set(*c.label, prefix + *c.label);
        c = cast<Loop>(rw.baseStmt(s));
        if (c.label) c.label = prefix + *c.label;
        if constexpr (std::is_same_v<Loop, StmtFor>) {
            c.name = own(c.name);
            if (c.indexName) c.indexName = own(*c.indexName);
        }
        return make(arena, std::move(c));
    }

    template <typename Declaration>
    Stmt renamedDeclaration(AstRewriter& rw, const Stmt& s) {
        Declaration c = cast<Declaration>(rw.baseStmt(s));
        c.name = own(c.name);
        return make(arena, std::move(c));
    }

    Stmt memberStmt(AstRewriter& rw, const Stmt& s) {
        switch (s.kind()) {
            case StmtKind::VarDecl: {
                Stmt copy = renamedDeclaration<StmtVarDecl>(rw, s);
                table.carryLateBinding(s, copy);
                return copy;
            }
            case StmtKind::FinDecl: return renamedDeclaration<StmtFinDecl>(rw, s);
            case StmtKind::LetDecl: return renamedDeclaration<StmtLetDecl>(rw, s);
            case StmtKind::InlineVar: return renamedDeclaration<StmtInlineVar>(rw, s);
            case StmtKind::InlineFin: return renamedDeclaration<StmtInlineFin>(rw, s);
            case StmtKind::InlineLet: return renamedDeclaration<StmtInlineLet>(rw, s);
            case StmtKind::RemDecl: return renamedDeclaration<StmtRemDecl>(rw, s);
            case StmtKind::InlineFor: {
                StmtInlineFor c = cast<StmtInlineFor>(rw.baseStmt(s));
                c.name = own(c.name);
                if (c.indexName) c.indexName = own(*c.indexName);
                return make(arena, std::move(c));
            }
            case StmtKind::Assignment: {
                // A parameter that is the caller's place is never assigned as a name.
                if (places.contains(cast<StmtAssignment>(s).name)) possible = false;
                return renamedDeclaration<StmtAssignment>(rw, s);
            }
            case StmtKind::Try: {
                StmtTry c = cast<StmtTry>(rw.baseStmt(s));
                if (c.catchName) c.catchName = own(*c.catchName);
                return make(arena, std::move(c));
            }
            case StmtKind::For: return renamedLoop<StmtFor>(rw, s);
            case StmtKind::While: return renamedLoop<StmtWhile>(rw, s);
            case StmtKind::Loop: return renamedLoop<StmtLoop>(rw, s);
            case StmtKind::Break: {
                StmtBreak c = cast<StmtBreak>(rw.baseStmt(s));
                if (c.label && labels.contains(*c.label)) c.label = *labels.get(*c.label);
                return make(arena, std::move(c));
            }
            case StmtKind::Continue: {
                StmtContinue c = cast<StmtContinue>(s);
                if (c.label && labels.contains(*c.label)) c.label = *labels.get(*c.label);
                return make(arena, std::move(c));
            }
            case StmtKind::Return: {
                // The last statement is not here (see run): this one leaves early.
                if (cast<StmtReturn>(s).value) possible = false;
                leavesCall = true;
                return leave(leaveCall);
            }
            default: return rw.baseStmt(s);
        }
    }

    /** The member's body, its calls to the block replaced by the block. */
    std::vector<Stmt> memberBody(const std::vector<Stmt>& body) {
        AstRewriter rw(arena);
        rw.onExpr = [this](AstRewriter& w, const Expr& e) { return memberExpr(w, e); };
        rw.onStmt = [this](AstRewriter& w, const Stmt& s) { return memberStmt(w, s); };
        rw.onExpandStmt = [this](AstRewriter& w, const Stmt& s) -> std::vector<Stmt> {
            const StmtExprStmt* statement = as<StmtExprStmt>(s);
            const ExprCall* called = statement ? as<ExprCall>(statement->expr) : nullptr;
            if (called) {
                if (const ExprLambda* const* given = blocks.get(calledName(*called))) return {runBlock(w, **given, *called)};
            }
            return {w.stmt(s)};
        };
        return rw.stmts(body);
    }

    // -- The block ----------------------------------------------------------

    /** One run of the block, for the member's call `body(…)`. */
    Stmt runBlock(AstRewriter& member, const ExprLambda& given, const ExprCall& called) {
        const BodyNames inside = BodyNames::of(arena, given.body);
        // A name the member binds in a pattern keeps its spelling, so the block must not mean another by it.
        for (const std::string& pattern : names.declared) {
            if (!renamed.contains(pattern) && inside.mentioned.count(pattern)) possible = false;
        }
        const TypeRefFunction* declared = nullptr;
        for (const Param& p : callee.params) {
            if (p.name == calledName(called)) declared = as<TypeRefFunction>(p.type);
        }
        IrType type = table.lookupLambdaType(given);
        const IrTypeFunction* function = irAs<IrTypeFunction>(type);
        if (!declared || !function || declared->params.size() != called.args.size()) {
            possible = false;
            return Stmt{};
        }
        const std::string label = prefix + "block" + std::to_string(blockRuns++);
        std::vector<Stmt> body;
        OrderedMap<std::string, Expr> lentPlaces;
        std::unordered_set<std::string> bound;
        for (size_t i = 0; i < called.args.size(); i++) {
            Expr value = member.expr(called.args[i]);
            // A block written with no parameters is handed the row all the same.
            const std::string row = i < given.params.size() ? given.params[i].name : label + "_" + std::to_string(i);
            const std::unordered_set<std::string> read = mentionedIn(arena, value);
            // The next argument is read before the earlier ones get their names.
            if (intersects(read, bound)) possible = false;
            Expr place = lent(value);
            IrType wanted = i < function->params.size() ? function->params[i] : IrType{};
            const ExprIdentifier* local = as<ExprIdentifier>(called.args[i]);
            const bool nameable = !inside.declared.count(row) && !intersects(read, inside.declared);
            // A `fin` of the member's holds its value as long as the block runs: the block reads it there, uncopied.
            const bool fixed = nameable && local && names.fixed.count(local->name) && !convertsArguments(table, wanted);
            if (fixed || (is<TypeRefReference>(declared->params[i]) && isPlace(place))) {
                if (!nameable) possible = false;
                lentPlaces.set(row, place);
                continue;
            }
            if (is<TypeRefReference>(declared->params[i]) && !isCall(place)) possible = false;
            body.push_back(bind(row, convertsArguments(table, wanted) ? explicitType(typeRefOf(arena, wanted)) : inferredType(), place));
            bound.insert(row);
        }
        bool leavesBlock = false;
        std::vector<Stmt> statements = blockBody(given, inside, lentPlaces, label, leavesBlock);
        if (leavesBlock) {
            body.push_back(leavable(std::move(statements), label));
        } else {
            body.insert(body.end(), statements.begin(), statements.end());
        }
        return block(std::move(body));
    }

    std::vector<Stmt> blockBody(const ExprLambda& given, const BodyNames& inside, const OrderedMap<std::string, Expr>& lentPlaces,
                                const std::string& label, bool& leavesBlock) {
        if (inside.countsScopes) possible = false;
        AstRewriter rw(arena);
        rw.onExpr = [&](AstRewriter& w, const Expr& e) -> Expr {
            if (const ExprIdentifier* id = as<ExprIdentifier>(e)) {
                const Expr* place = lentPlaces.get(id->name);
                return place ? *place : e;
            }
            if (const ExprLambda* closure = as<ExprLambda>(e)) {
                // A closure captures names; one that stands for a place is not a name.
                for (const auto& [captured, _] : table.lookupLambdaCaptures(*closure)) {
                    if (lentPlaces.contains(captured)) possible = false;
                }
                return e;
            }
            Expr copy = w.baseExpr(e);
            carry(e, copy);
            return copy;
        };
        int32_t loops = 0;
        rw.onStmt = [&](AstRewriter& w, const Stmt& s) -> Stmt {
            switch (s.kind()) {
                case StmtKind::For:
                case StmtKind::While:
                case StmtKind::Loop:
                case StmtKind::InlineFor: {
                    loops++;
                    Stmt copy = w.baseStmt(s);
                    loops--;
                    return copy;
                }
                case StmtKind::Assignment:
                    if (lentPlaces.contains(cast<StmtAssignment>(s).name)) possible = false;
                    return w.baseStmt(s);
                case StmtKind::Break: {
                    const StmtBreak& c = cast<StmtBreak>(s);
                    if (loops > 0 || c.label || c.value) return w.baseStmt(s);
                    leavesCall = true;
                    return leave(leaveCall);
                }
                case StmtKind::Continue:
                    if (loops > 0 || cast<StmtContinue>(s).label) return s;
                    leavesBlock = true;
                    return leave(label);
                case StmtKind::Return:
                    if (cast<StmtReturn>(s).value) possible = false;
                    leavesBlock = true;
                    return leave(label);
                case StmtKind::VarDecl: {
                    Stmt copy = w.baseStmt(s);
                    table.carryLateBinding(s, copy);
                    return copy;
                }
                default: return w.baseStmt(s);
            }
        };
        return rw.stmts(withoutTailReturn(given.body));
    }

    /** [body] with the value its last line gives evaluated and dropped: the call wants none. */
    std::vector<Stmt> withoutTailReturn(std::vector<Stmt> body) {
        const StmtReturn* last = body.empty() ? nullptr : as<StmtReturn>(body.back());
        if (!last) return body;
        Expr value = last->value;
        int32_t line = last->line, column = last->column;
        body.pop_back();
        if (value) body.push_back(make(arena, StmtExprStmt{value, line, column}));
        return body;
    }

    // -- The call -----------------------------------------------------------

    /** The declarations that hold what the call is given; `possible` is cleared when one cannot be held. */
    std::vector<Stmt> bindArguments() {
        std::vector<Stmt> held;
        if (call.receiver) {
            Expr receiver = lent(call.receiver);
            if (isPlace(receiver)) {
                places.set(callee.receiverName, receiver);
            } else if (isCall(receiver)) {
                std::string spelled = prefix + callee.receiverName;
                held.push_back(bind(spelled, inferredType(), receiver));
                renamed.set(callee.receiverName, spelled);
            } else {
                possible = false;
            }
        }
        if (call.args.size() != callee.params.size()) possible = false;
        for (size_t i = 0; possible && i < callee.params.size(); i++) {
            const Param& p = callee.params[i];
            const Expr& arg = call.args[i];
            if (is<ExprNamedArg>(arg) || is<ExprSpread>(arg) || p.returnsOwnership || p.variadic) {
                possible = false;
            } else if (isInlineParam(p)) {
                const ExprLambda* given = as<ExprLambda>(arg);
                if (!given || !isPlainBlock(*given)) possible = false;
                else blocks.set(p.name, given);
            } else if (isBorrowed(p)) {
                Expr place = lent(arg);
                if (isPlace(place)) places.set(p.name, place);
                else possible = false;
            } else {
                std::string spelled = prefix + p.name;
                held.push_back(bind(spelled, explicitType(p.type), arg));
                renamed.set(p.name, spelled);
            }
        }
        return held;
    }

    /** A block that runs in the scope it is written in: no capture list, no receiver, nothing to suspend. */
    static bool isPlainBlock(const ExprLambda& given) {
        return given.captures.empty() && !given.captureDefault && given.captureExclusions.empty() && given.receivers.empty() &&
               given.typeParams.empty() && !given.variadic && given.kind == CallableKind::FUNC;
    }

    std::optional<std::vector<Stmt>> run(const std::vector<Stmt>& calleeBody) {
        prefix = "__inline" + std::to_string(enclosing.next) + "_";
        leaveCall = prefix + "call";
        std::vector<Stmt> held = bindArguments();
        if (!possible || names.countsScopes || names.makesClosures) return std::nullopt;
        for (const std::string& local : localNamesDeclaredIn(calleeBody)) {
            // A local that hides a parameter would need two spellings for one name.
            if (renamed.contains(local) || places.contains(local) || blocks.contains(local)) return std::nullopt;
            renamed.set(local, prefix + local);
        }
        // What is left are the names the member reads from its module, or binds in a pattern.
        for (const std::unordered_set<std::string>* read : {&names.mentioned, &names.declared}) {
            for (const std::string& free : *read) {
                if (renamed.contains(free) || places.contains(free) || blocks.contains(free)) continue;
                if (enclosing.declared.count(free)) return std::nullopt;
            }
        }
        std::vector<Stmt> body = memberBody(withoutTailReturn(calleeBody));
        if (!possible) return std::nullopt;
        enclosing.next++;
        if (leavesCall) {
            held.push_back(leavable(std::move(body), leaveCall));
        } else {
            held.insert(held.end(), body.begin(), body.end());
        }
        return std::vector<Stmt>{block(std::move(held))};
    }
};

}  // namespace

std::optional<std::vector<Stmt>> expand(Arena& arena, SymbolTable& table, const FuncDecl& callee, const std::vector<Stmt>& body,
                                        const BodyNames& names, const InlineCall& call, EnclosingFunction& enclosing,
                                        const std::unordered_set<std::string>& properties) {
    Expansion expansion{arena, table, callee, names, call, enclosing, properties, {}, {}, {}, {}, {}, {}, 0, false, true};
    return expansion.run(body);
}

}  // namespace InlineCallables
}  // namespace azora
