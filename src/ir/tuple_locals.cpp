#include "ir/tuple_locals.h"

#include "base/ordered.h"
#include "ir/ir_optimizer.h"
#include "ir/ir_rewriter.h"

#include <optional>
#include <utility>
#include <vector>

namespace azora {
namespace TupleLocals {

namespace {

using IrRewriting::Local;
using IrRewriting::localOf;
using IrRewriting::Rewriter;
using IrRewriting::Stmts;

/** How many statements a function may have before the tuple it returns and still be written where it is called. */
constexpr size_t LONGEST_PRELUDE = 8;
/** How many tuples one function's body may have split: functions may make each other's tuples without end. */
constexpr int32_t MOST_SPLIT = 128;

/** What a tuple's local is replaced by. */
struct Parts {
    /** The code that makes the values, which declares a local for each. */
    Stmts made;
    std::vector<IrExprVar*> values;
    /** Which of [values] this block is to free. */
    std::vector<bool> owned;
};

struct Splitter {
    Arena& arena;
    const std::function<bool(const std::string&)>& returnsBorrow;
    const std::function<bool(const IrType&)>& copied;
    /** Whether a tuple's block has an owner; without one it is held as a plain address. */
    bool owns;
    OrderedMap<std::string, const IrFunction*> functions;
    OrderedSet<std::string> packs;
    OrderedSet<std::string> enums;

    /** The function being gone through: its borrowed parameters, and how many tuples of it were split. */
    OrderedSet<std::string> borrowed;
    int32_t count = 0;

    enum class Hold { Plain, Owned, Lent, Copied, Unknown };

    /** Held in a register, or shared by everyone who has it: nobody frees one. */
    bool plain(const IrType& type) const {
        switch (type.kind()) {
            case IrTypeKind::Integer:
            case IrTypeKind::Bool:
            case IrTypeKind::Char:
            case IrTypeKind::Float:
            case IrTypeKind::Double:
            case IrTypeKind::String:
                return true;
            case IrTypeKind::Tuple: return !owns;
            case IrTypeKind::Named: return enums.contains(irCast<IrTypeNamed>(type).name);
            default: return false;
        }
    }

    static bool place(const IrExpr& e) {
        if (is<IrExprVar>(e)) return true;
        const IrExprMember* m = as<IrExprMember>(e);
        return m && place(m->target);
    }

    /** Whose a value of a tuple is, [lent] naming the borrows of the code it stands in. */
    Hold holdOf(const IrExpr& value, const OrderedSet<std::string>& lent) const {
        IrType type = typeOf(value);
        if (plain(type)) return Hold::Plain;
        const IrTypeNamed* named = irAs<IrTypeNamed>(type);
        if (!irIs<IrTypeArray>(type) && !irIs<IrTypeTuple>(type) && !(named && packs.contains(named->name))) return Hold::Unknown;
        switch (value.kind()) {
            case IrExprKind::Var:
                if (lent.contains(cast<IrExprVar>(value).name)) return Hold::Lent;
                return copied(type) ? Hold::Copied : Hold::Unknown;
            case IrExprKind::Member:
            case IrExprKind::Index:
            case IrExprKind::TupleAccess:
                return copied(type) ? Hold::Copied : Hold::Unknown;
            case IrExprKind::StructCtor:
            case IrExprKind::ArrayLiteral:
            case IrExprKind::TupleLit:
                return Hold::Owned;
            case IrExprKind::Call: {
                const IrExprCall& c = cast<IrExprCall>(value);
                if (c.receiver) return Hold::Unknown;
                if (c.name == "__take" || c.name == "__isolated") return Hold::Owned;
                const IrFunction* const* f = functions.get(c.name);
                if (!f) return Hold::Unknown;
                if (returnsBorrow(c.name)) return Hold::Lent;
                return irEquals((*f)->returnType, type) ? Hold::Owned : Hold::Unknown;
            }
            default:
                return Hold::Unknown;
        }
    }

    IrExpr call(const std::string& name, const IrExpr& value) const { return make(arena, IrExprCall{name, {value}, typeOf(value), {}}); }

    /**
     * Declares a local for each value of [tuple], as part of what [local] is
     * replaced by. [own] names the locals only [tuple] still has a use for.
     */
    bool declare(const Local& local, const IrExprTupleLit& tuple, const OrderedSet<std::string>& lent, OrderedSet<std::string> own, Parts& parts) {
        const IrTypeTuple& type = irCast<IrTypeTuple>(local.type);
        const std::vector<IrType>& types = type.elements;
        if (types.size() != tuple.elements.size()) return false;
        std::vector<OrderedSet<std::string>> later(types.size());
        for (size_t i = types.size(); i-- > 0;) {
            Stmts one{make(arena, IrStmtExprStmt{tuple.elements[i]})};
            later[i] = IrOptimizer().referencedNames(one);
            if (i + 1 < types.size()) {
                for (const std::string& n : later[i + 1]) later[i].add(n);
            }
        }
        for (size_t i = 0; i < types.size(); i++) {
            IrExpr value = tuple.elements[i];
            if (!irEquals(typeOf(value), types[i])) return false;
            Hold hold = holdOf(value, lent);
            // A part declared a borrow is seen where it is.
            if (type.lends(i) && (hold == Hold::Copied || hold == Hold::Unknown)) {
                if (!place(value)) return false;
                hold = Hold::Lent;
            }
            const IrExprVar* var = hold == Hold::Lent ? nullptr : as<IrExprVar>(value);
            // The value of a local nothing else asks for is moved out of it, not copied.
            if (var && hold != Hold::Plain && own.contains(var->name) && !(i + 1 < types.size() && later[i + 1].contains(var->name))) {
                value = call("__take", value);
                hold = Hold::Owned;
            }
            if (hold == Hold::Unknown) return false;
            if (hold == Hold::Copied) value = call("__isolated", value);
            bool owns = hold == Hold::Owned || hold == Hold::Copied;
            IrExprVar* to = make(arena, IrExprVar{local.name + "_" + std::to_string(i), types[i]});
            parts.made.push_back(make(arena, IrStmtVarDecl{to->name, types[i], value, std::nullopt, true, false, owns}));
            parts.values.push_back(to);
            parts.owned.push_back(owns);
        }
        return true;
    }

    /** Statements that can stand in the caller's block as they are: none leaves it, and none puts something off. */
    static bool plainPrelude(const Stmts& stmts) {
        for (const IrStmt& s : stmts) {
            switch (s.kind()) {
                case IrStmtKind::VarDecl:
                case IrStmtKind::FinDecl:
                case IrStmtKind::LetDecl:
                    if (localOf(s)->deferred) return false;
                    break;
                case IrStmtKind::Assignment:
                case IrStmtKind::MemberAssign:
                case IrStmtKind::IndexAssign:
                case IrStmtKind::ExprStmt:
                case IrStmtKind::Assert:
                    break;
                case IrStmtKind::Scope:
                    if (!plainPrelude(cast<IrStmtScope>(s).body)) return false;
                    break;
                case IrStmtKind::If: {
                    const IrStmtIf& c = cast<IrStmtIf>(s);
                    if (!plainPrelude(c.thenBranch) || (c.elseBranch && !plainPrelude(*c.elseBranch))) return false;
                    break;
                }
                default:
                    return false;
            }
        }
        return true;
    }

    /** What [made] calls is written here: its statements, then the values of the tuple it returns. */
    std::optional<Parts> written(const Local& local, const IrExprCall& made) {
        const IrFunction* const* found = functions.get(made.name);
        if (!found || made.receiver) return std::nullopt;
        const IrFunction& f = **found;
        if (f.body.empty() || f.body.size() > LONGEST_PRELUDE + 1 || f.isTask || f.isUnsafe || f.isFailable || f.isReactive || f.variadicParam ||
            f.resultParam || f.params.size() != made.args.size() || !irEquals(f.returnType, local.type)) {
            return std::nullopt;
        }
        for (const std::string& held : f.heldParams) {
            if (!held.empty()) return std::nullopt;
        }
        const IrStmtReturn* last = as<IrStmtReturn>(f.body.back());
        const IrExprTupleLit* tuple = last ? as<IrExprTupleLit>(last->value) : nullptr;
        Stmts prelude(f.body.begin(), f.body.end() - 1);
        if (!tuple || !plainPrelude(prelude) || IrOptimizer().referencedNames(f.body).contains(f.name)) return std::nullopt;

        OrderedMap<std::string, IrExpr> given;
        OrderedSet<std::string> lent = borrowed;
        Parts parts;
        std::string mark = "_in" + std::to_string(count);
        for (size_t i = 0; i < made.args.size(); i++) {
            const auto& [name, type] = f.params[i];
            const IrExpr& argument = made.args[i];
            if (!irEquals(typeOf(argument), type)) return std::nullopt;
            if (f.refParams.contains((int32_t)i)) {
                // What was lent is spoken of by its own name.
                if (!place(argument)) return std::nullopt;
                given.set(name, argument);
            } else if (plain(type) && !irIs<IrTypeTuple>(type)) {
                IrExprVar* held = make(arena, IrExprVar{name + mark, type});
                parts.made.push_back(make(arena, IrStmtFinDecl{held->name, type, argument}));
                given.set(name, IrExpr(held));
            } else {
                return std::nullopt;
            }
        }
        OrderedSet<std::string> locals;
        OrderedSet<std::string> own;
        for (const IrStmt& s : prelude) {
            std::optional<Local> l = localOf(s);
            if (l && l->ownsValue) own.add(l->name + mark);
        }
        Rewriter here{arena,
                      [&](const IrExpr& e) -> IrExpr {
                          const IrExprVar* v = as<IrExprVar>(e);
                          if (!v) return {};
                          if (const IrExpr* argument = given.get(v->name)) return *argument;
                          if (locals.contains(v->name)) return make(arena, IrExprVar{v->name + mark, v->type});
                          return {};
                      },
                      [&](const std::string& name, bool declared) -> std::optional<std::string> {
                          if (declared) {
                              // A name that already means something here could not be told from it.
                              if (given.contains(name) || !locals.add(name)) return std::nullopt;
                              return name + mark;
                          }
                          if (locals.contains(name)) return name + mark;
                          const IrExpr* argument = given.get(name);
                          const IrExprVar* v = argument ? as<IrExprVar>(*argument) : nullptr;
                          if (!v) return std::nullopt;
                          return v->name;
                      },
                      {},
                      {}};
        for (const IrStmt& s : prelude) parts.made.push_back(here.stmt(s));
        IrExpr values = here.expr(last->value);
        if (here.refused) return std::nullopt;
        // A borrowed parameter's value stays its owner's; the caller's own local lent for one does too.
        for (int32_t i : f.refParams) {
            if (const IrExprVar* v = as<IrExprVar>(made.args[(size_t)i])) lent.add(v->name);
        }
        if (!declare(local, cast<IrExprTupleLit>(values), lent, own, parts)) return std::nullopt;
        return parts;
    }

    /** [rest] of the block of [local], which its [parts] stand in for; none where the tuple is used whole. */
    std::optional<Stmts> apart(const Local& local, const Parts& parts, const Stmts& rest) {
        auto part = [&](const IrExpr& e) -> std::optional<size_t> {
            const IrExprTupleAccess* a = as<IrExprTupleAccess>(e);
            const IrExprVar* v = a ? as<IrExprVar>(a->target) : nullptr;
            if (!v || v->name != local.name || a->index < 0 || (size_t)a->index >= parts.values.size()) return std::nullopt;
            if (!irEquals(a->type, parts.values[(size_t)a->index]->type)) return std::nullopt;
            return (size_t)a->index;
        };
        Rewriter there{arena, {}, {}, {}, {}};
        there.instead = [&](const IrExpr& e) -> IrExpr {
            // A part moved out of the tuple is moved out of its local, or read where someone else has it.
            if (const IrExprCall* taken = as<IrExprCall>(e); taken && taken->name == "__take" && taken->args.size() == 1) {
                std::optional<size_t> i = part(taken->args[0]);
                if (i && !parts.owned[*i]) return IrExpr(parts.values[*i]);
            }
            if (std::optional<size_t> i = part(e)) return IrExpr(parts.values[*i]);
            if (const IrExprVar* v = as<IrExprVar>(e)) {
                if (v->name == local.name) there.refused = true;
                return e;
            }
            if (is<IrExprLambda>(e)) {
                Stmts one{make(arena, IrStmtExprStmt{e})};
                const IrExprLambda& l = cast<IrExprLambda>(e);
                bool captures = l.byRefCaptures.contains(local.name) || l.valueCaptures.contains(local.name) ||
                                l.captureInitializers.contains(local.name) || IrOptimizer().referencedNames(one).contains(local.name) ||
                                IrOptimizer().referencedNames(l.body).contains(local.name);
                if (captures) there.refused = true;
                return e;
            }
            return {};
        };
        there.named = [&](const std::string& name, bool) -> std::optional<std::string> {
            if (name == local.name) return std::nullopt;
            return name;
        };
        // `let (id, at) = …`: the local each value is given to takes it over.
        there.declaration = [&](const IrStmt& s, const Local& d) -> IrStmt {
            const IrExprCall* taken = as<IrExprCall>(d.initializer);
            std::optional<size_t> i = part(taken && taken->name == "__take" && taken->args.size() == 1 ? taken->args[0] : d.initializer);
            if (!i || d.name == local.name) return {};
            bool takes = d.ownsValue && parts.owned[*i];
            IrExpr value(parts.values[*i]);
            if (takes) value = call("__take", value);
            auto same = [&](auto c) {
                c.initializer = value;
                c.ownsValue = takes;
                return IrStmt(make(arena, std::move(c)));
            };
            if (const IrStmtVarDecl* v = as<IrStmtVarDecl>(s)) return same(*v);
            if (const IrStmtFinDecl* f = as<IrStmtFinDecl>(s)) return same(*f);
            return same(cast<IrStmtLetDecl>(s));
        };
        Stmts out;
        for (const IrStmt& s : rest) {
            out.push_back(there.stmt(s));
            if (there.refused) return std::nullopt;
        }
        return out;
    }

    /** [stmts], one block, with its tuple locals split. */
    Stmts block(Stmts stmts) {
        for (size_t i = 0; i < stmts.size(); i++) {
            std::optional<Local> local = localOf(stmts[i]);
            if (!local || local->deferred || !irIs<IrTypeTuple>(local->type) || count >= MOST_SPLIT) continue;
            std::optional<Parts> parts;
            if (const IrExprTupleLit* t = as<IrExprTupleLit>(local->initializer)) {
                parts.emplace();
                if (!declare(*local, *t, borrowed, {}, *parts)) continue;
            } else if (const IrExprCall* c = as<IrExprCall>(local->initializer)) {
                parts = written(*local, *c);
            }
            if (!parts) continue;
            std::optional<Stmts> rest = apart(*local, *parts, Stmts(stmts.begin() + (std::ptrdiff_t)i + 1, stmts.end()));
            if (!rest) continue;
            count++;
            stmts.resize(i);
            stmts.insert(stmts.end(), parts->made.begin(), parts->made.end());
            stmts.insert(stmts.end(), rest->begin(), rest->end());
            i--;
        }
        return stmts;
    }

    /** [body] with the tuples of each of its blocks split, inside closures too. */
    Stmts body(const Stmts& stmts) {
        Rewriter each{arena, {}, {}, [this](Stmts one) { return block(std::move(one)); }, {}};
        each.instead = [&](const IrExpr& e) -> IrExpr {
            const IrExprLambda* l = as<IrExprLambda>(e);
            if (!l) return {};
            IrExprLambda c = *l;
            OrderedSet<std::string> around = borrowed;
            // How a closure was lent its parameters is not said here: their values are taken as borrowed.
            for (const IrParam& p : c.params) borrowed.add(p.first);
            c.body = body(c.body);
            borrowed = around;
            return make(arena, std::move(c));
        };
        Stmts out = each.all(stmts);
        return each.refused ? stmts : out;
    }
};

}  // namespace

IrProgram split(Arena& arena, const IrProgram& program, const std::function<bool(const std::string&)>& returnsBorrow,
                const std::function<bool(const IrType&)>& copied, bool owns) {
    Splitter splitter{arena, returnsBorrow, copied, owns, {}, {}, {}, {}, 0};
    for (const IrFunction* f : program.functions()) splitter.functions.set(f->name, f);
    for (const IrTopLevel& item : program.items) {
        if (const IrTopLevelStruct* s = as<IrTopLevelStruct>(item)) splitter.packs.add(s->name);
        else if (const IrTopLevelEnum* e = as<IrTopLevelEnum>(item)) splitter.enums.add(e->name);
    }
    IrProgram out = program;
    for (IrTopLevel& item : out.items) {
        if (const IrTopLevelFunc* f = as<IrTopLevelFunc>(item)) {
            splitter.borrowed = {};
            for (int32_t i : f->function.refParams) splitter.borrowed.add(f->function.params[(size_t)i].first);
            splitter.count = 0;
            IrTopLevelFunc c = *f;
            c.function.body = splitter.body(c.function.body);
            item = make(arena, std::move(c));
        } else if (const IrTopLevelTest* t = as<IrTopLevelTest>(item)) {
            splitter.borrowed = {};
            splitter.count = 0;
            IrTopLevelTest c = *t;
            c.body = splitter.body(c.body);
            item = make(arena, std::move(c));
        }
    }
    return out;
}

}  // namespace TupleLocals
}  // namespace azora
