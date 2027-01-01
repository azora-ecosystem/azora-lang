// Ownership cleanup: the drops the IR inserts.
//
// A by-value parameter whose type allocates takes ownership of its argument
// (OWNERSHIP_BORROWING_DIP §10): the caller gave the value away (`take`, or a
// temporary), so the callee destroys it unless it moves it on. Other by-value
// parameters - `Copy` values, erased type parameters - keep the convention
// where the call site frees a temporary the callee does not keep.
//
// A `Copy` pack given by value is lent: the callee copies what it keeps of it.
// An `async` function runs on after the call, so it owns a copy of its own.
// A closure is lent one the same way. Its type does not say what its body
// keeps, so the body copies what it keeps, and a call through a function value
// frees a pack built or moved for the call afterwards. Of any other value a
// closure is given, the closures of the program say whether one keeps it: where
// none does, the call frees it too.
//
// A pack given to a by-value parameter of spec type is seen through a view made
// at the call. A callee that only looks at it (SpecViews) is lent the caller's
// pack. One that may keep the view owns the pack with it, so it is given a pack
// nothing else owns: a copy of a `Copy` place, or the value moved or built there.
// A call through a function value gives one when some closure may keep the view.
#include "ir/ownership_cleanup.h"

#include "base/text.h"
#include "ir/deferred.h"
#include "ir/ir_optimizer.h"
#include "ir/ir_rewriter.h"
#include "ir/mangling.h"
#include "ir/text_cleanup.h"

#include <algorithm>
#include <deque>
#include <memory>
#include <unordered_map>

namespace azora {
namespace OwnershipCleanup {

namespace {

/** The packs with their fields; [tuples]: the program knows `Copy`, so every tuple block has one owner. */
struct Fields : OrderedMap<std::string, OrderedMap<std::string, IrField>> {
    bool tuples = false;
    /** Which of them are unions, whose members share one place. */
    OrderedSet<std::string> unions;
};
using TextCleanup::holdsText;
using TextCleanup::isText;
using Functions = OrderedMap<std::string, const IrFunction*>;
using IndexSets = OrderedMap<std::string, OrderedSet<int32_t>>;

const OrderedSet<int32_t>& orEmpty(const IndexSets& sets, const std::string& name) {
    static const OrderedSet<int32_t> empty;
    const OrderedSet<int32_t>* found = sets.get(name);
    return found ? *found : empty;
}

/** A type whose values are allocations an owner frees: a pack, an array or a tuple. */
bool allocates(const IrType& type, const Fields& fields) {
    if (irIs<IrTypeArray>(type)) return true;
    if (irIs<IrTypeTuple>(type)) return fields.tuples;
    const IrTypeNamed* named = irAs<IrTypeNamed>(type);
    return named && fields.contains(named->name);
}

/** What a value of [type] is when it is there. */
const IrType& presentType(const IrType& type) {
    const IrTypeNullable* optional = irAs<IrTypeNullable>(type);
    return optional ? optional->inner : type;
}

/** The two values `a ?? b` chooses between; null for any other expression. */
const IrExprCall* coalescing(const IrExpr& value) {
    const IrExprCall* c = as<IrExprCall>(value);
    return c && c->name == Intrinsics::NULL_COALESCE && c->args.size() == 2 ? c : nullptr;
}

/** A type parameter's erased slot: its value's real type is known only at the call site. */
bool erased(const IrType& type) {
    if (irIs<IrTypeAny>(type)) return true;
    const IrTypeNullable* n = irAs<IrTypeNullable>(type);
    return n && irIs<IrTypeAny>(n->inner);
}

/** A tuple generic code sees with a type parameter's value among its parts: what one owns is known to who built it. */
bool erasedTuple(const IrType& type) {
    const IrTypeTuple* tuple = irAs<IrTypeTuple>(type);
    if (!tuple) return false;
    return std::any_of(tuple->elements.begin(), tuple->elements.end(), [](const IrType& part) {
        const IrTypeArray* array = irAs<IrTypeArray>(part);
        return erased(part) || erasedTuple(part) || (array && erased(array->element));
    });
}

/**
 * Whether [type] is an array, a tuple or a pack with a type parameter's values
 * in it: a callee given one leaves destroying it to its caller, who may know
 * what they are.
 */
bool leftToCaller(const IrType& type) {
    if (const IrTypeArray* array = irAs<IrTypeArray>(type)) return erased(array->element);
    const IrTypeNamed* named = irAs<IrTypeNamed>(type);
    return named ? std::any_of(named->args.begin(), named->args.end(), erased) : erasedTuple(type);
}

/** The variable a part of a tuple is read from, through the tuples between: `t` in `t.1` and `t.1.0`. */
const IrExprVar* wholeOf(const IrExpr& part) {
    const IrExprTupleAccess* access = as<IrExprTupleAccess>(part);
    if (!access) return nullptr;
    const IrExprVar* whole = as<IrExprVar>(access->target);
    return whole ? whole : wholeOf(access->target);
}

/** Whether a value of [type] given to a [parameter] of a type parameter's type, or of its optional's, is held there in a cell. */
bool crossesInCell(const IrType& type, const IrType& parameter) {
    if (irIs<IrTypeAny>(parameter)) return IrTypes::crossesInCell(type);
    if (!erased(parameter)) return false;
    const IrTypeNullable* optional = irAs<IrTypeNullable>(type);
    return IrTypes::crossesInCell(optional ? optional->inner : type);
}

/** Whether a closure declared with a parameter of [declared] may be called through a type that says [seen]: they are one, or generic code sees one of them. */
bool reaches(const IrType& declared, const IrType& seen) {
    if (irEquals(declared, seen) || erased(declared) || erased(seen)) return true;
    if (declared.kind() != seen.kind()) return false;
    if (const IrTypeNullable* optional = irAs<IrTypeNullable>(declared)) return reaches(optional->inner, irAs<IrTypeNullable>(seen)->inner);
    if (const IrTypeArray* array = irAs<IrTypeArray>(declared)) return reaches(array->element, irAs<IrTypeArray>(seen)->element);
    if (const IrTypeTuple* tuple = irAs<IrTypeTuple>(declared)) {
        const IrTypeTuple* other = irAs<IrTypeTuple>(seen);
        return tuple->elements.size() == other->elements.size() &&
               std::equal(tuple->elements.begin(), tuple->elements.end(), other->elements.begin(), reaches);
    }
    if (const IrTypeNamed* named = irAs<IrTypeNamed>(declared)) return named->name == irAs<IrTypeNamed>(seen)->name;
    return irIs<IrTypeFunction>(declared) || irIs<IrTypeMap>(declared) || irIs<IrTypeSet>(declared) || irIs<IrTypePointer>(declared);
}

/** What a closure of type [type] is called with: its parameters, then its receivers. */
std::vector<IrType> parametersOf(const IrTypeFunction& type) {
    std::vector<IrType> all = type.params;
    all.insert(all.end(), type.receivers.begin(), type.receivers.end());
    return all;
}

/**
 * [function] taking what it returns of a tuple it was given, `return pair.1`,
 * out of that tuple. Generic code hands on a type parameter's value as it is,
 * so the caller owns the part and can free the tuple with what is left in it.
 */
IrFunction returningTakenParts(Arena& arena, const IrFunction& function, const std::function<bool(const IrType&)>& transferred) {
    OrderedSet<std::string> given;
    for (size_t i = 0; i < function.params.size(); i++) {
        const auto& [name, type] = function.params[i];
        if (function.refParams.contains((int32_t)i) || function.shownParams.contains((int32_t)i)) continue;
        if (erasedTuple(type) || transferred(type)) given.add(name);
    }
    if (given.empty() || function.isTask) return function;
    std::function<IrExpr(const IrExpr&)> taken = [&](const IrExpr& value) -> IrExpr {
        if (const IrExprIfExpr* choice = as<IrExprIfExpr>(value)) {
            IrExprIfExpr c = *choice;
            c.thenExpr = taken(c.thenExpr);
            c.elseExpr = taken(c.elseExpr);
            return make(arena, std::move(c));
        }
        // A returned tuple may rearrange owned parts. Clear each source
        // slot as it moves so destroying the old shell leaves the new one intact.
        if (const IrExprTupleLit* tuple = as<IrExprTupleLit>(value)) {
            IrExprTupleLit c = *tuple;
            const IrTypeTuple& shape = irCast<IrTypeTuple>(c.type);
            for (size_t i = 0; i < c.elements.size(); i++) {
                if (shape.lends(i)) continue;
                const IrExprVar* param = as<IrExprVar>(c.elements[i]);
                if (param && given.contains(param->name) && transferred(param->type)) {
                    c.elements[i] = make(arena, IrExprCall{"__take", {c.elements[i]}, param->type, {}});
                } else {
                    c.elements[i] = taken(c.elements[i]);
                }
            }
            return make(arena, std::move(c));
        }
        const IrExprVar* whole = wholeOf(value);
        IrType type = typeOf(value);
        if (!whole || !given.contains(whole->name) || !(erased(type) || erasedTuple(type) || transferred(type))) return value;
        for (const IrExprTupleAccess* a = as<IrExprTupleAccess>(value); a; a = as<IrExprTupleAccess>(a->target)) {
            const IrTypeTuple* owner = irAs<IrTypeTuple>(typeOf(a->target));
            if (!owner || owner->lends((size_t)a->index)) return value;
        }
        return make(arena, IrExprCall{"__take", {value}, type, {}});
    };
    bool readLater = false;
    IrRewriting::Rewriter rewriter{arena, [](const IrExpr& e) { return is<IrExprLambda>(e) ? e : IrExpr{}; }, {},
                                   [&](IrRewriting::Stmts stmts) {
                                       for (IrStmt& stmt : stmts) {
                                           if (is<IrStmtDefer>(stmt)) readLater = true;
                                           const IrStmtReturn* back = as<IrStmtReturn>(stmt);
                                           if (back && back->value) stmt = make(arena, IrStmtReturn{taken(back->value)});
                                       }
                                       return stmts;
                                   },
                                   {}};
    IrFunction out = function;
    out.body = rewriter.all(function.body);
    // Deferred code runs after the value is read, and may look at the tuple.
    return rewriter.refused || readLater ? function : out;
}

/** A receiver that names storage - a local, or a field of one. */
bool purePlace(const IrExpr& expr) {
    if (is<IrExprVar>(expr)) return true;
    const IrExprMember* m = as<IrExprMember>(expr);
    return m && purePlace(m->target);
}

/** The local a `when` looks at, where it takes a payload out of a value that has no name of its own. */
constexpr const char* CASE_LOCAL = "__owner_case_";

/** Whether [name] is a local made to hold what a `when` looks at: by [takingPayloads], or where its patterns are compared by `==`. */
bool lookedAtByCases(const std::string& name) { return startsWith(name, CASE_LOCAL) || startsWith(name, "__subject_"); }

/**
 * [body] taking a payload out of the variant enum a `when` looks at, not out
 * of the name its branch gives the payload: `take m` in `.Loaded(m) { … }`
 * empties the enum's own cell, or the payload would have two owners. So does
 * a `return m`, unless the function [lends] what it returns. A `Copy` payload
 * stays where it is, and what is taken is a copy.
 */
std::vector<IrStmt> takingPayloads(Arena& arena, const std::vector<IrStmt>& body, const OrderedSet<std::string>& ownedSlots,
                                   const std::function<bool(const IrType&)>& plain, const std::function<bool(const IrType&)>& copied, bool lends) {
    int32_t number = 0;
    auto settled = [&](const IrStmtWhen& choice, const IrStmt& written) -> IrStmt {
        IrType type = typeOf(choice.scrutinee);
        const IrTypeNamed* named = irAs<IrTypeNamed>(presentType(type));
        // A caught error is of no known type: a branch that knows its case knows the enum too.
        bool caught = irIs<IrTypeAny>(type);
        if (!caught && !(named && ownedSlots.contains(named->name))) return written;
        bool place = purePlace(choice.scrutinee);
        std::string name = CASE_LOCAL + std::to_string(number);
        IrExpr whole = place ? choice.scrutinee : IrExpr(make(arena, IrExprVar{name, type}));
        if (irIs<IrTypeNullable>(type)) whole = make(arena, IrExprNumCast{whole, presentType(type)});
        bool taken = false;
        IrStmtWhen c = choice;
        for (IrWhenBranch& branch : c.branches) {
            OrderedMap<std::string, size_t> bound;
            IrExpr held = whole;
            for (const IrExpr& pattern : branch.patterns) {
                const IrExprSlotPattern* known = as<IrExprSlotPattern>(pattern);
                if (known && caught) held = make(arena, IrExprNumCast{whole, make(arena, IrTypeNamed{known->slotName})});
                for (size_t i = 0; known && i < known->bindings.size(); i++) bound.set(known->bindings[i], i);
            }
            if (bound.empty()) continue;
            auto payload = [&](const IrExpr& value) -> IrExpr {
                const IrExprVar* given = as<IrExprVar>(value);
                const size_t* at = given ? bound.get(given->name) : nullptr;
                if (!at || plain(given->type)) return {};
                taken = true;
                if (copied(given->type)) return make(arena, IrExprCall{"__isolated", {value}, given->type, {}});
                IrExpr cell = make(arena, IrExprMember{held, "__" + std::to_string(*at), given->type});
                return make(arena, IrExprCall{"__take", {cell}, given->type, {}});
            };
            std::function<IrExpr(const IrExpr&)> returned = [&](const IrExpr& value) -> IrExpr {
                if (const IrExprIfExpr* e = as<IrExprIfExpr>(value)) {
                    IrExprIfExpr either = *e;
                    either.thenExpr = returned(either.thenExpr);
                    either.elseExpr = returned(either.elseExpr);
                    return make(arena, std::move(either));
                }
                if (copied(typeOf(value))) return value;
                IrExpr given = payload(value);
                return given ? given : value;
            };
            IrRewriting::Rewriter rewriter{arena, {}, {}, {}, {}};
            rewriter.entersEffects = true;
            rewriter.instead = [&](const IrExpr& e) -> IrExpr {
                const IrExprCall* call = as<IrExprCall>(e);
                if (call && call->name == "__take" && call->args.size() == 1) return payload(call->args[0]);
                const IrExprLambda* lambda = as<IrExprLambda>(e);
                if (!lambda) return {};
                IrExprLambda with = *lambda;
                for (auto& [captured, value] : with.captureInitializers) value = rewriter.expr(value);
                return make(arena, std::move(with));
            };
            rewriter.block = [&](IrRewriting::Stmts stmts) {
                for (IrStmt& stmt : stmts) {
                    const IrStmtReturn* back = as<IrStmtReturn>(stmt);
                    if (back && back->value && !lends) stmt = make(arena, IrStmtReturn{returned(back->value)});
                }
                return stmts;
            };
            std::vector<IrStmt> now = rewriter.all(branch.body);
            if (rewriter.refused) return written;
            branch.body = std::move(now);
        }
        if (!taken) return written;
        if (place) return make(arena, std::move(c));
        number++;
        c.scrutinee = make(arena, IrExprVar{name, type});
        return make(arena, IrStmtScope{{make(arena, IrStmtFinDecl{name, type, choice.scrutinee}), make(arena, std::move(c))}});
    };
    IrRewriting::Rewriter each{arena, {}, {}, {}, {}};
    each.entersEffects = true;
    each.instead = [&](const IrExpr& e) -> IrExpr {
        const IrExprLambda* lambda = as<IrExprLambda>(e);
        if (!lambda) return {};
        IrExprLambda with = *lambda;
        with.body = takingPayloads(arena, lambda->body, ownedSlots, plain, copied, false);
        for (auto& [captured, value] : with.captureInitializers) value = each.expr(value);
        return make(arena, std::move(with));
    };
    each.block = [&](IrRewriting::Stmts stmts) {
        for (IrStmt& stmt : stmts) {
            if (const IrStmtWhen* choice = as<IrStmtWhen>(stmt)) stmt = settled(*choice, stmt);
        }
        return stmts;
    };
    std::vector<IrStmt> out = each.all(body);
    return each.refused ? body : out;
}

/** A by-value parameter's type whose argument the call site lends: a `Copy` pack, there or not, or a tuple ([copied]) at no erased type. */
bool lentByValue(const IrType& type, const std::function<bool(const IrType&)>& copied) {
    if (irIs<IrTypeTuple>(type)) return copied(type);
    const IrTypeNamed* named = irAs<IrTypeNamed>(presentType(type));
    if (!named || !copied(type)) return false;
    for (const IrType& a : named->args) {
        if (erased(a)) return false;
    }
    return true;
}

/** Builtin container members that keep their arguments. */
bool stores(const IrExprMethodCall& call) {
    static const char* const storing[] = {"add", "insert", "put", "push", "addFirst", "addLast", "set"};
    bool named = false;
    for (const char* s : storing) named = named || call.name == s;
    IrType t = typeOf(call.target);
    return named && (irIs<IrTypeArray>(t) || irIs<IrTypeSet>(t) || irIs<IrTypeMap>(t));
}

/** Whether [call] takes an element out of an array, which the caller then owns. */
bool takesOut(const IrExprMethodCall& call) {
    return irIs<IrTypeArray>(typeOf(call.target)) &&
           (call.name == "removeAt" || call.name == "removeFirst" || call.name == "removeLast" || call.name == "pop");
}

/** Whether compiler intrinsic [name] keeps its argument [index]: a move, or a value stored behind a pointer. */
bool keptByIntrinsic(const std::string& name, size_t index) {
    return name == "__take" || name == "__alloc" || (name == "__derefAssign" && index == 1);
}

struct Context {
    Functions functions;
    IndexSets retained;
    Fields fields;
    std::function<bool(const IrType&)> copied;
    OrderedSet<std::string> fresh;
    std::function<bool(const std::string&)> returnsBorrow;
    std::function<bool(const IrType&)> transferredByValue;
    std::function<bool(const std::string&)> variadic;
    IndexSets returnedOnly;
    /** Of [retained], what a function keeps besides handing it back. */
    IndexSets kept;
    /** The tuple parameters each function moves a part out of (`take pair.0`), by function; none is known of one compiled before. */
    IndexSets emptied;
    /** Struct -> field -> the drop field of the type parameter the field stores (storedParameter). */
    OrderedMap<std::string, OrderedMap<std::string, std::string>> drops;
    /** Functions whose every result is new, or a parameter handed back ([returnedOnly] says which). */
    OrderedSet<std::string> passing;
    /** Functions whose erased result the caller always owns (handedResults). */
    OrderedSet<std::string> handed;
    /** The program has `__witness_drop`: some code describes a type generic code may let go of. */
    bool dropping = false;
    /** Which spec parameters are only looked at. */
    SpecViews* views = nullptr;
    /** The specs some pack implements, by name. */
    OrderedMap<std::string, const IrSpecTable*> specs;
    /** The enums whose value may hold an allocation: a variant with a payload. */
    OrderedSet<std::string> ownedSlots;
    /** What each of those enums' cases hold. */
    OrderedMap<std::string, const IrVariantShape*> variants;
    /** An error raised may be a `variant error`'s value, an allocation whoever catches it owns. */
    bool raisesValues = false;
    /** The enums: values that own nothing. */
    OrderedSet<std::string> choices;
    /** The bridge functions, which have no body here. */
    OrderedMap<std::string, const IrTopLevelExtern*> bridges;
    /** The program's closures, each a function here under a name of its own; none where some are out of sight. */
    OrderedMap<std::string, const IrTypeFunction*> closures;
    /** The names of variables a closure is lent, and of the program's own: what one holds may change while a closure runs. */
    OrderedSet<std::string> reachable;
    /** What [settles] found, by function; false for one it is looking at. */
    std::shared_ptr<OrderedMap<std::string, bool>> settled = std::make_shared<OrderedMap<std::string, bool>>();
    /** By type, the closures a call through a function value of that type may run. */
    std::shared_ptr<std::unordered_map<std::string, std::vector<std::string>>> reached = std::make_shared<std::unordered_map<std::string, std::vector<std::string>>>();

    /**
     * Whether a closure that answers [declared] may be called through a type that
     * says [seen]: an answer may be dropped, be there for sure where an optional is
     * expected, or be seen as a spec, but a pack is never a number or a text.
     */
    bool answers(const IrType& declared, const IrType& seen) const {
        const IrType& one = presentType(declared);
        const IrType& other = presentType(seen);
        if (reaches(one, other)) return true;
        auto closed = [&](const IrType& type) {
            const IrTypeNamed* named = irAs<IrTypeNamed>(type);
            bool written = IrTypes::isNumeric(type) || irIs<IrTypeBool>(type) || irIs<IrTypeChar>(type) || irIs<IrTypeString>(type);
            return named ? fields.contains(named->name) : written || irIs<IrTypeArray>(type);
        };
        return !closed(one) || !closed(other);
    }

    /** The closures a call through a function value of [type] may run; none when that is not known. */
    const std::vector<std::string>& reachedBy(const IrTypeFunction& type) const {
        static const std::vector<std::string> unknown;
        if (closures.empty()) return unknown;
        std::vector<IrType> given = parametersOf(type);
        std::string key;
        for (const IrType& parameter : given) key += toString(parameter) + ";";
        key += toString(type.ret);
        auto known = reached->find(key);
        if (known != reached->end()) return known->second;
        std::vector<std::string> names;
        for (const auto& [name, declared] : closures) {
            std::vector<IrType> taken = parametersOf(*declared);
            if (taken.size() == given.size() && std::equal(taken.begin(), taken.end(), given.begin(), reaches) && answers(declared->ret, type.ret)) names.push_back(name);
        }
        return reached->emplace(key, std::move(names)).first->second;
    }

    /**
     * Whether working out [value] neither changes nor destroys a value with a
     * block in it: a literal, a place, a number made of such, or a call of a
     * function that does no more.
     */
    bool settles(const IrExpr& value) const {
        auto all = [&](const std::vector<IrExpr>& parts) { return std::all_of(parts.begin(), parts.end(), [&](const IrExpr& part) { return settles(part); }); };
        switch (value.kind()) {
            case IrExprKind::Var:
            case IrExprKind::IntLiteral:
            case IrExprKind::DoubleLiteral:
            case IrExprKind::StringLiteral:
            case IrExprKind::EnumLiteral:
            case IrExprKind::BoolLiteral:
            case IrExprKind::CharLiteral:
            case IrExprKind::UnitLiteral:
            case IrExprKind::IncDec: return true;
            case IrExprKind::Member: return settles(cast<IrExprMember>(value).target);
            case IrExprKind::TupleAccess: return settles(cast<IrExprTupleAccess>(value).target);
            case IrExprKind::Index: return settles(cast<IrExprIndex>(value).target) && settles(cast<IrExprIndex>(value).index);
            case IrExprKind::NumCast: return settles(cast<IrExprNumCast>(value).value);
            case IrExprKind::Unary: return keepsNothing(typeOf(value)) && settles(cast<IrExprUnary>(value).operand);
            case IrExprKind::Binary: {
                const IrExprBinary& e = cast<IrExprBinary>(value);
                return keepsNothing(typeOf(e.left)) && keepsNothing(typeOf(e.right)) && settles(e.left) && settles(e.right);
            }
            case IrExprKind::IfExpr: {
                const IrExprIfExpr& e = cast<IrExprIfExpr>(value);
                return settles(e.condition) && settles(e.thenExpr) && settles(e.elseExpr);
            }
            case IrExprKind::Call: {
                const IrExprCall& c = cast<IrExprCall>(value);
                return !c.receiver && keepsNothing(c.type) && all(c.args) && settles(c.name);
            }
            default: return false;
        }
    }

    bool settles(const std::vector<IrStmt>& body) const {
        auto plain = [&](const IrType& type, const IrExpr& value) { return keepsNothing(type) && settles(value); };
        return std::all_of(body.begin(), body.end(), [&](const IrStmt& stmt) {
            switch (stmt.kind()) {
                case IrStmtKind::VarDecl: return plain(cast<IrStmtVarDecl>(stmt).type, cast<IrStmtVarDecl>(stmt).initializer);
                case IrStmtKind::FinDecl: return plain(cast<IrStmtFinDecl>(stmt).type, cast<IrStmtFinDecl>(stmt).initializer);
                case IrStmtKind::LetDecl: return plain(cast<IrStmtLetDecl>(stmt).type, cast<IrStmtLetDecl>(stmt).initializer);
                case IrStmtKind::Assignment: return plain(typeOf(cast<IrStmtAssignment>(stmt).value), cast<IrStmtAssignment>(stmt).value);
                case IrStmtKind::MemberAssign: {
                    const IrStmtMemberAssign& s = cast<IrStmtMemberAssign>(stmt);
                    return plain(typeOf(s.value), s.value) && settles(s.target);
                }
                case IrStmtKind::ExprStmt: return settles(cast<IrStmtExprStmt>(stmt).expr);
                case IrStmtKind::Return: return !cast<IrStmtReturn>(stmt).value || settles(cast<IrStmtReturn>(stmt).value);
                case IrStmtKind::Scope: return settles(cast<IrStmtScope>(stmt).body);
                case IrStmtKind::While: return settles(cast<IrStmtWhile>(stmt).condition) && settles(cast<IrStmtWhile>(stmt).body);
                case IrStmtKind::If: {
                    const IrStmtIf& s = cast<IrStmtIf>(stmt);
                    return settles(s.condition) && settles(s.thenBranch) && (!s.elseBranch || settles(*s.elseBranch));
                }
                case IrStmtKind::For: {
                    const IrStmtFor& s = cast<IrStmtFor>(stmt);
                    return settles(s.start) && settles(s.end) && (!s.step || settles(s.step)) && settles(s.body);
                }
                case IrStmtKind::Break:
                case IrStmtKind::Continue: return true;
                default: return false;
            }
        });
    }

    bool settles(const std::string& name) const {
        if (const bool* known = settled->get(name)) return *known;
        const IrFunction* const* function = functions.get(name);
        if (!function || (*function)->body.empty() || (*function)->isTask) return false;
        settled->set(name, false);
        bool found = std::all_of((*function)->params.begin(), (*function)->params.end(), [&](const IrParam& param) {
            // One it owns goes with the call.
            return !isClosure(presentType(param.second)) && !ownsParameter(**function, (int32_t)(&param - (*function)->params.data()));
        }) && settles((*function)->body);
        settled->set(name, found);
        return found;
    }

    /** Whether no closure a call through a function value of [type] may run is in [sets] with its parameter [index]; false when they are not known. */
    bool noneOf(const IrTypeFunction& type, int32_t index, const IndexSets& sets) const {
        const std::vector<std::string>& names = reachedBy(type);
        return !names.empty() && std::none_of(names.begin(), names.end(), [&](const std::string& name) { return orEmpty(sets, name).contains(index); });
    }

    /** Whether every implementer of member [name] of [type], a spec, only looks at its argument [index]: none is in [kept] or [returned] with it. */
    bool memberOnlyLooks(const IrType& type, const std::string& name, int32_t index, const IndexSets& kept, const IndexSets& returned) const {
        const IrTypeNamed* named = irAs<IrTypeNamed>(type);
        const IrSpecTable* const* spec = named ? specs.get(named->name) : nullptr;
        if (!spec || (*spec)->impls.empty()) return false;
        return std::all_of((*spec)->impls.begin(), (*spec)->impls.end(), [&](const IrSpecImpl& impl) {
            const std::string* function = impl.methodFuncs.get(name);
            return function && functions.contains(*function) && !orEmpty(kept, *function).contains(index + 1) && !orEmpty(returned, *function).contains(index + 1);
        });
    }

    /** Whether some closure a call through a function value of [type] may run is in [sets] with its parameter [index]. */
    bool anyOf(const IrTypeFunction& type, int32_t index, const IndexSets& sets) const {
        const std::vector<std::string>& names = reachedBy(type);
        return std::any_of(names.begin(), names.end(), [&](const std::string& name) { return orEmpty(sets, name).contains(index); });
    }

    bool ownsField(const IrType& owner, const std::string& name) const {
        const IrTypeNamed* named = irAs<IrTypeNamed>(owner);
        const OrderedMap<std::string, IrField>* fs = named ? fields.get(named->name) : nullptr;
        const IrField* field = fs ? fs->get(name) : nullptr;
        return field && field->ownsValue;
    }

    /** The payload [built], a value of a variant enum, takes from its argument [index]; none for a pack. */
    const IrVariantPayload* payload(const IrExprStructCtor& built, size_t index) const {
        const IrVariantShape* const* shape = variants.get(built.name);
        return shape ? (*shape)->payload(built, index) : nullptr;
    }

    /** Whether [built] owns what its argument [index] gives it. */
    bool ownsPart(const IrExprStructCtor& built, size_t index) const {
        if (const IrVariantPayload* part = payload(built, index)) return !part->borrowed;
        return index < built.fieldNames.size() && ownsField(built.type, built.fieldNames[index]);
    }

    /** A temporary can give up a field only if its destructor does not need the whole pack. */
    bool takesField(const IrExprMember& part) const {
        IrType type = typeOf(part.target);
        const IrTypeNamed* owner = irAs<IrTypeNamed>(type);
        return owner && loose(part.type) && ownsField(type, part.name) && !functions.contains(owner->name + "_dtor");
    }

    /** Whether storing a place of [type] copies what it holds: a `Copy` type, or a closure. */
    bool copiedWhereStored(const IrType& type) const { return copied(type) || isClosure(presentType(type)); }

    /** Whether a value of [type] nobody owns is a block to free, when it is there. */
    bool loose(const IrType& type) const { return holdsBlock(presentType(type)) || isClosure(presentType(type)); }

    /** Whether a value of [type] is a block of its own: a pack, one seen as its spec, an array, or a variant enum's case with what it holds. */
    bool holdsBlock(const IrType& type) const {
        const IrTypeNamed* named = irAs<IrTypeNamed>(type);
        return allocates(type, fields) || (named && (ownedSlots.contains(named->name) || specs.contains(named->name)));
    }

    /** Whether a value of [type] stays when the one it was read from goes: a number, a text, a plain choice, or an optional one. */
    bool keepsNothing(const IrType& type) const {
        if (const IrTypeNullable* optional = irAs<IrTypeNullable>(type)) return keepsNothing(optional->inner);
        if (const IrTypeNamed* n = irAs<IrTypeNamed>(type)) {
            return !fields.contains(n->name) && !specs.contains(n->name) && !ownedSlots.contains(n->name);
        }
        return irIs<IrTypeUnit>(type) || irIs<IrTypeString>(type) || irIs<IrTypeInteger>(type) || irIs<IrTypeBool>(type) ||
               irIs<IrTypeChar>(type) || irIs<IrTypeISize>(type) || irIs<IrTypeUSize>(type) || irIs<IrTypeHalf>(type) ||
               irIs<IrTypeFloat>(type) || irIs<IrTypeDouble>(type) || irIs<IrTypeQuad>(type) || irIs<IrTypeVector>(type);
    }

    /**
     * Whether a value of [type] may show something it does not own: a pack with
     * a borrow field, a tuple with a borrowed part, an enum with such a payload,
     * a closure with what it captured, or anything with one of these inside.
     */
    bool mayShow(const IrType& type) const {
        OrderedSet<std::string> seen;
        return mayShow(type, seen);
    }

    bool mayShow(const IrType& type, OrderedSet<std::string>& seen) const {
        if (const IrTypeNullable* optional = irAs<IrTypeNullable>(type)) return mayShow(optional->inner, seen);
        if (const IrTypeArray* array = irAs<IrTypeArray>(type)) return !erased(array->element) && mayShow(array->element, seen);
        if (const IrTypeTuple* tuple = irAs<IrTypeTuple>(type)) {
            return !tuple->lent.empty() || std::any_of(tuple->elements.begin(), tuple->elements.end(), [&](const IrType& part) { return mayShow(part, seen); });
        }
        const IrTypeNamed* named = irAs<IrTypeNamed>(type);
        return named ? mayShow(named->name, seen) : isClosure(type);
    }

    bool mayShow(const std::string& name, OrderedSet<std::string>& seen) const {
        if (!seen.add(name)) return false;
        if (const OrderedMap<std::string, IrField>* held = fields.get(name)) {
            return std::any_of(held->begin(), held->end(), [&](const auto& entry) {
                const IrField& field = entry.second;
                if (field.ownsValue) return mayShow(field.type, seen);
                return !irIs<IrTypePointer>(field.type) && !keepsNothing(presentType(field.type));
            });
        }
        if (const IrVariantShape* const* shape = variants.get(name)) {
            for (const IrVariantCase& known : (*shape)->cases) {
                for (const IrVariantPayload& payload : known.payloads) {
                    if (payload.borrowed || mayShow(payload.type, seen)) return true;
                }
            }
        }
        const IrSpecTable* const* table = specs.get(name);
        return table && std::any_of((*table)->impls.begin(), (*table)->impls.end(), [&](const IrSpecImpl& impl) { return mayShow(impl.typeName, seen); });
    }

    /** Whether what [function] answers may show a part of what it was lent. */
    bool lends(const IrFunction& function) const {
        if (returnsBorrow(function.name)) return true;
        return mayShow(function.returnType);
    }

    /** Whether [type] is a spec: its value is a pack seen through a view, which goes with it. */
    bool sees(const IrType& type) const {
        const IrTypeNamed* named = irAs<IrTypeNamed>(type);
        return named && specs.contains(named->name);
    }

    /** The drop field that destroys what [owner]'s field [name] holds, when generic code lets it go. */
    const std::string* dropFor(const IrType& owner, const std::string& name) const {
        const IrTypeNamed* named = irAs<IrTypeNamed>(owner);
        const OrderedMap<std::string, std::string>* byField = named ? drops.get(named->name) : nullptr;
        return byField ? byField->get(name) : nullptr;
    }

    /** Whether a value of [type], a pack, reaches a parameter of type [parameter], a spec or an optional one, through a view of it. */
    bool seenThroughView(const IrType& type, const IrType& parameter) const {
        const IrTypeNamed* pack = irAs<IrTypeNamed>(type);
        const IrTypeNamed* spec = irAs<IrTypeNamed>(presentType(parameter));
        return pack && spec && fields.contains(pack->name) && specs.contains(spec->name);
    }

    /** Whether [value] reaches [parameter], a spec, through views: it is a pack, or an `if` of the spec choosing among packs. */
    bool seenThroughView(const IrExpr& value, const IrType& parameter) const {
        if (seenThroughView(typeOf(value), parameter)) return true;
        const IrExprIfExpr* choice = as<IrExprIfExpr>(value);
        return choice && irEquals(choice->type, parameter) &&
               (seenThroughView(choice->thenExpr, parameter) || seenThroughView(choice->elseExpr, parameter));
    }

    /** A function that implements [member] of [spec], a type with members called through it; none for any other type. */
    const IrFunction* implementer(const IrType& spec, const std::string& member) const {
        const IrTypeNamed* named = irAs<IrTypeNamed>(spec);
        const IrSpecTable* const* table = named ? specs.get(named->name) : nullptr;
        if (!table) return nullptr;
        for (const IrSpecImpl& impl : (*table)->impls) {
            const std::string* name = impl.methodFuncs.get(member);
            const IrFunction* const* function = name ? functions.get(*name) : nullptr;
            if (function) return *function;
        }
        return nullptr;
    }

    /** The type of argument [index] of [member] of [spec], a spec given by value; none for any other argument. */
    IrType memberView(const IrType& spec, const std::string& member, int32_t index) const {
        // An implementer's function takes the pack before the member's own arguments.
        const IrFunction* function = implementer(spec, member);
        if (!function || function->refParams.contains(index + 1) || index + 1 >= (int32_t)function->params.size()) return {};
        const IrType& type = function->params[(size_t)index + 1].second;
        return sees(presentType(type)) ? type : IrType{};
    }

    /** Whether [member] of [spec] may keep the view it sees the pack [argument] through, its argument [index]. */
    bool memberKeepsView(const IrType& spec, const std::string& member, int32_t index, const IrExpr& argument) const {
        IrType view = memberView(spec, member, index);
        return view && seenThroughView(argument, view) && !views->memberLooksOnly(irCast<IrTypeNamed>(spec).name, member, index);
    }

    /** Whether [member] of [spec] is given a view as its argument [index], and is done with it when it returns. */
    bool memberLooksAt(const IrType& spec, const std::string& member, int32_t index) const {
        return memberView(spec, member, index) && views->memberLooksOnly(irCast<IrTypeNamed>(spec).name, member, index);
    }

    /** Whether [function] owns its by-value parameter [index] and destroys it. */
    bool ownsParameter(const IrFunction& function, int32_t index) const {
        // A closure is lent what it is given: nothing asks for a `take` there.
        if (closures.contains(function.name)) return false;
        if (function.refParams.contains(index) || function.shownParams.contains(index)) return false;
        if ((function.variadicParam && index == *function.variadicParam) ||
            (index == (int32_t)function.params.size() - 1 && variadic(function.name))) {
            return false;
        }
        if (index < 0 || index >= (int32_t)function.params.size()) return false;
        const IrType& type = presentType(function.params[(size_t)index].second);
        const IrTypeNamed* named = irAs<IrTypeNamed>(type);
        // A task reads what it was given after the call is over, so nothing the caller has can be lent to it.
        if (function.isTask && lentByValue(type, copied)) return true;
        bool block = allocates(type, fields) || (named && ownedSlots.contains(named->name));
        return block && transferredByValue(type) && !leftToCaller(type);
    }
};

/**
 * Functions whose erased result (a `T` or a `T?`) the caller always owns: one
 * moved out of a place, built, cloned or handed on by another such call, or
 * none - never a parameter nor a place the function still holds. A function
 * without a body here is one where [given] says so.
 */
OrderedSet<std::string> handedResults(const Functions& functions, const IndexSets& returned,
                                      const std::function<bool(const std::string&)>& returnsBorrow, const OrderedSet<std::string>& fresh,
                                      const OrderedSet<std::string>& given) {
    std::vector<const IrFunction*> candidates;
    OrderedSet<std::string> handed;
    for (const auto& [name, f] : functions) {
        if (f->body.empty() && given.contains(name)) handed.add(name);
        if (!erased(f->returnType) || f->body.empty() || returnsBorrow(name) || !orEmpty(returned, name).empty()) continue;
        candidates.push_back(f);
        handed.add(name);
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (const IrFunction* function : candidates) {
            if (!handed.contains(function->name)) continue;
            OrderedSet<std::string> owned;
            bool ok = true;
            std::function<bool(const IrExpr&)> ownedValue = [&](const IrExpr& value) -> bool {
                switch (value.kind()) {
                    case IrExprKind::StructCtor:
                    case IrExprKind::ArrayLiteral:
                        return true;
                    case IrExprKind::Var: {
                        const std::string& n = cast<IrExprVar>(value).name;
                        return n == "__null" || owned.contains(n);
                    }
                    case IrExprKind::Call: {
                        const std::string& n = cast<IrExprCall>(value).name;
                        return n == "__take" || n == "__isolated" || n == "__witness_clone" || handed.contains(n) || fresh.contains(n);
                    }
                    case IrExprKind::NumCast: return ownedValue(cast<IrExprNumCast>(value).value);
                    case IrExprKind::IfExpr: {
                        const IrExprIfExpr& e = cast<IrExprIfExpr>(value);
                        return ownedValue(e.thenExpr) && ownedValue(e.elseExpr);
                    }
                    default:
                        return false;
                }
            };
            std::function<void(const std::vector<IrStmt>&)> walk = [&](const std::vector<IrStmt>& stmts) {
                for (const IrStmt& stmt : stmts) {
                    switch (stmt.kind()) {
                        case IrStmtKind::VarDecl: {
                            const IrStmtVarDecl& local = cast<IrStmtVarDecl>(stmt);
                            if (local.dropDescriptor) owned.add(local.name);
                            break;
                        }
                        // A binding that never changes holds what it was given.
                        case IrStmtKind::FinDecl:
                            if (ownedValue(cast<IrStmtFinDecl>(stmt).initializer)) owned.add(cast<IrStmtFinDecl>(stmt).name);
                            break;
                        case IrStmtKind::Return:
                            if (!ownedValue(cast<IrStmtReturn>(stmt).value)) ok = false;
                            break;
                        case IrStmtKind::Scope: walk(cast<IrStmtScope>(stmt).body); break;
                        case IrStmtKind::If: {
                            const IrStmtIf& s = cast<IrStmtIf>(stmt);
                            walk(s.thenBranch);
                            if (s.elseBranch) walk(*s.elseBranch);
                            break;
                        }
                        case IrStmtKind::While: walk(cast<IrStmtWhile>(stmt).body); break;
                        case IrStmtKind::For: walk(cast<IrStmtFor>(stmt).body); break;
                        case IrStmtKind::ForEach: walk(cast<IrStmtForEach>(stmt).body); break;
                        case IrStmtKind::Loop: walk(cast<IrStmtLoop>(stmt).body); break;
                        case IrStmtKind::When: {
                            const IrStmtWhen& s = cast<IrStmtWhen>(stmt);
                            for (const IrWhenBranch& b : s.branches) walk(b.body);
                            if (s.elseBranch) walk(*s.elseBranch);
                            break;
                        }
                        case IrStmtKind::Try: {
                            const IrStmtTry& s = cast<IrStmtTry>(stmt);
                            walk(s.body);
                            if (s.catchBody) walk(*s.catchBody);
                            break;
                        }
                        default:
                            break;
                    }
                }
            };
            walk(function->body);
            if (!ok) {
                handed.remove(function->name);
                changed = true;
            }
        }
    }
    return handed;
}

/**
 * What makes a new array without a body that says so: `.[n]`, and a bridge
 * function that returns one (`toChars`), unless it returns a borrow.
 */
OrderedSet<std::string> arrayMakers(const IrProgram& program, const std::function<bool(const std::string&)>& returnsBorrow) {
    OrderedSet<std::string> makers;
    makers.add(Intrinsics::ARRAY_FILL);
    for (const IrTopLevel& item : program.items) {
        const IrTopLevelExtern* e = as<IrTopLevelExtern>(item);
        if (e && irIs<IrTypeArray>(presentType(e->returnType)) && !returnsBorrow(e->name)) makers.add(e->name);
    }
    return makers;
}

/**
 * Functions whose every result is a new allocation the caller then owns, the
 * [makers] among them. A place of a `Copy` type counts: a `return` hands the
 * caller a copy of it; and so does a parameter the function owns, which it
 * gives up. With [passed], the parameters each function hands back, one may
 * also hand back a parameter its call site lends it, or answer a type
 * parameter's value.
 */
OrderedSet<std::string> freshResults(const Context& context, const OrderedSet<std::string>& makers, const Facts& given, const IndexSets* passed = nullptr) {
    auto copied = [&](const IrType& type) { return context.copiedWhereStored(type); };
    std::vector<const IrFunction*> candidates;
    for (const auto& [name, f] : context.functions) {
        const IrType& answered = presentType(f->returnType);
        bool block = context.loose(answered) || irIs<IrTypeTuple>(f->returnType) || (passed && irIs<IrTypeAny>(answered));
        if (block && !f->isTask && !context.returnsBorrow(f->name) && !given.kept.contains(f->name)) candidates.push_back(f);
    }
    // Optimistic: recursion is assumed fresh until a return says otherwise.
    OrderedSet<std::string> fresh = makers;
    for (const IrFunction* f : candidates) fresh.add(f->name);
    for (const std::string& name : passed ? given.passing : given.fresh) {
        if (context.functions.contains(name)) fresh.add(name);
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (const IrFunction* function : candidates) {
            if (!fresh.contains(function->name)) continue;
            OrderedSet<std::string> owned;
            for (size_t i = 0; i < function->params.size(); i++) {
                int32_t at = (int32_t)i;
                bool lent = function->refParams.contains(at) || function->shownParams.contains(at);
                if (passed ? !lent : context.ownsParameter(*function, at)) owned.add(function->params[i].first);
            }
            bool ok = true;
            std::function<bool(const IrExpr&)> freshValue = [&](const IrExpr& value) -> bool {
                // Only a temporary that partOf can take apart gives up its parts.
                // A local, even one this function owns, stays where it is.
                auto temporary = [&](const IrExpr& target) {
                    return (is<IrExprCall>(target) || is<IrExprStructCtor>(target) || is<IrExprMember>(target) ||
                            is<IrExprTupleAccess>(target)) && freshValue(target);
                };
                switch (value.kind()) {
                    case IrExprKind::StructCtor:
                    case IrExprKind::ArrayLiteral:
                    case IrExprKind::TupleLit:
                    case IrExprKind::Lambda:
                        return true;
                    case IrExprKind::Call: {
                        const IrExprCall& c = cast<IrExprCall>(value);
                        if (const IrExprCall* either = coalescing(value)) return freshValue(either->args[0]) && freshValue(either->args[1]);
                        // What it answers is new, and so is what it hands back.
                        auto answersNew = [&](const std::string& name) {
                            if (!fresh.contains(name)) return false;
                            if (!passed) return true;
                            const OrderedSet<int32_t>& back = orEmpty(*passed, name);
                            return std::all_of(back.begin(), back.end(), [&](int32_t i) { return i < (int32_t)c.args.size() && freshValue(c.args[(size_t)i]); });
                        };
                        if (const IrTypeFunction* closure = c.receiver ? irAs<IrTypeFunction>(typeOf(c.receiver)) : nullptr) {
                            const std::vector<std::string>& names = context.reachedBy(*closure);
                            return !names.empty() && std::all_of(names.begin(), names.end(), answersNew);
                        }
                        return c.name == "__take" || c.name == "__isolated" || (passed && c.name == "__witness_clone") || answersNew(c.name);
                    }
                    case IrExprKind::MethodCall: return takesOut(cast<IrExprMethodCall>(value));
                    case IrExprKind::NumCast: {
                        const IrExprNumCast& seen = cast<IrExprNumCast>(value);
                        bool whole = irEquals(presentType(seen.type), presentType(typeOf(seen.value))) || context.seenThroughView(typeOf(seen.value), seen.type);
                        return whole && freshValue(seen.value);
                    }
                    case IrExprKind::CatchExpr: return freshValue(cast<IrExprCatchExpr>(value).expr) && freshValue(cast<IrExprCatchExpr>(value).fallback);
                    case IrExprKind::Var: {
                        const IrExprVar& place = cast<IrExprVar>(value);
                        return place.name == "__null" || owned.contains(place.name) || copied(place.type);
                    }
                    case IrExprKind::Member: {
                        const IrExprMember& part = cast<IrExprMember>(value);
                        return copied(part.type) || (context.takesField(part) && temporary(part.target));
                    }
                    case IrExprKind::TupleAccess: {
                        const IrExprTupleAccess& part = cast<IrExprTupleAccess>(value);
                        const IrTypeTuple* tuple = irAs<IrTypeTuple>(typeOf(part.target));
                        if (!tuple || tuple->lends((size_t)part.index)) return false;
                        if (const IrExprTupleLit* literal = as<IrExprTupleLit>(part.target)) {
                            return (size_t)part.index < literal->elements.size() && freshValue(literal->elements[(size_t)part.index]);
                        }
                        return temporary(part.target);
                    }
                    case IrExprKind::Index: return copied(typeOf(value));
                    case IrExprKind::IfExpr: {
                        const IrExprIfExpr& e = cast<IrExprIfExpr>(value);
                        return freshValue(e.thenExpr) && freshValue(e.elseExpr);
                    }
                    default:
                        return false;
                }
            };
            std::function<void(const std::vector<IrStmt>&)> walk = [&](const std::vector<IrStmt>& stmts) {
                for (const IrStmt& stmt : stmts) {
                    switch (stmt.kind()) {
                        case IrStmtKind::VarDecl:
                            if (cast<IrStmtVarDecl>(stmt).ownsValue) owned.add(cast<IrStmtVarDecl>(stmt).name);
                            break;
                        case IrStmtKind::FinDecl: {
                            const IrStmtFinDecl& s = cast<IrStmtFinDecl>(stmt);
                            // An erased binding that never changes holds what it was given (`fin old = take self.v`).
                            bool given = passed && irIs<IrTypeAny>(presentType(s.type)) && freshValue(s.initializer);
                            if (s.ownsValue || given) owned.add(s.name);
                            break;
                        }
                        case IrStmtKind::LetDecl:
                            if (cast<IrStmtLetDecl>(stmt).ownsValue) owned.add(cast<IrStmtLetDecl>(stmt).name);
                            break;
                        case IrStmtKind::Return:
                            if (!freshValue(cast<IrStmtReturn>(stmt).value)) ok = false;
                            break;
                        case IrStmtKind::Scope: walk(cast<IrStmtScope>(stmt).body); break;
                        case IrStmtKind::If: {
                            const IrStmtIf& s = cast<IrStmtIf>(stmt);
                            walk(s.thenBranch);
                            if (s.elseBranch) walk(*s.elseBranch);
                            break;
                        }
                        case IrStmtKind::While: walk(cast<IrStmtWhile>(stmt).body); break;
                        case IrStmtKind::For: walk(cast<IrStmtFor>(stmt).body); break;
                        case IrStmtKind::ForEach: walk(cast<IrStmtForEach>(stmt).body); break;
                        case IrStmtKind::Loop: walk(cast<IrStmtLoop>(stmt).body); break;
                        case IrStmtKind::When: {
                            const IrStmtWhen& s = cast<IrStmtWhen>(stmt);
                            for (const IrWhenBranch& b : s.branches) walk(b.body);
                            if (s.elseBranch) walk(*s.elseBranch);
                            break;
                        }
                        case IrStmtKind::Try: {
                            const IrStmtTry& s = cast<IrStmtTry>(stmt);
                            walk(s.body);
                            if (s.catchBody) walk(*s.catchBody);
                            break;
                        }
                        default:
                            break;
                    }
                }
            };
            walk(function->body);
            if (!ok) {
                fresh.remove(function->name);
                changed = true;
            }
        }
    }
    return fresh;
}

/**
 * The by-value parameters each function keeps beyond the call, and those it
 * hands back. [lent] names, by function, the `Copy` parameters the call site
 * lends (borrowedCopies): taking one takes a copy, which keeps nothing of
 * what the caller gave. [copied] tells a `Copy` type, which a function value
 * is lent too (lentByValue). [emptied] is given the tuple parameters each
 * function moves a part out of.
 */
std::pair<IndexSets, IndexSets> keptAndReturned(const Context& context, const Facts& given,
                                                const OrderedMap<std::string, OrderedSet<std::string>>& lent, IndexSets& emptied) {
    const Functions& functions = context.functions;
    const std::function<bool(const IrType&)>& copied = context.copied;
    IndexSets retained;
    IndexSets returnedBy;
    for (const auto& [name, f] : functions) {
        retained.set(name, orEmpty(given.kept, name));
        returnedBy.set(name, orEmpty(given.returned, name));
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (const auto& [functionName, function] : functions) {
            if (given.kept.contains(function->name)) continue;
            OrderedSet<int32_t>& found = *retained.get(function->name);
            OrderedSet<int32_t>& returnedHere = *returnedBy.get(function->name);
            OrderedMap<std::string, int32_t> parameters;
            for (size_t i = 0; i < function->params.size(); i++) {
                if (!function->refParams.contains((int32_t)i)) parameters.set(function->params[i].first, (int32_t)i);
            }
            OrderedMap<std::string, int32_t> aliases;
            const OrderedSet<std::string>* copies = lent.get(function->name);
            // `take` of a lent parameter takes a copy.
            auto copiedTake = [&](const IrExprCall& c) {
                const IrExprVar* taken = c.name == "__take" && c.args.size() == 1 ? as<IrExprVar>(c.args[0]) : nullptr;
                return taken && copies && copies->contains(taken->name) && !aliases.contains(taken->name);
            };
            std::function<std::optional<int32_t>(const IrExpr&)> parameter = [&](const IrExpr& value) -> std::optional<int32_t> {
                if (const IrExprVar* v = as<IrExprVar>(value)) {
                    if (const int32_t* a = aliases.get(v->name)) return *a;
                    if (const int32_t* p = parameters.get(v->name)) return *p;
                    return std::nullopt;
                }
                if (const IrExprCall* c = as<IrExprCall>(value)) {
                    if (c->name == "__take" && c->args.size() == 1 && !copiedTake(*c)) return parameter(c->args[0]);
                    return std::nullopt;
                }
                return std::nullopt;
            };
            // A type parameter's value that goes on from a tuple nobody took it out of
            // is in both: the tuple is then as good as kept, and is not freed under it.
            auto wholeTuple = [&](const IrExpr& part) -> std::optional<int32_t> {
                const IrExprVar* whole = wholeOf(part);
                IrType type = typeOf(part);
                if (!whole || !(erased(type) || erasedTuple(type))) return std::nullopt;
                const int32_t* p = parameters.get(whole->name);
                return p ? std::optional<int32_t>(*p) : std::nullopt;
            };
            // Code that knows it has a text is lent it, and gets an owner of its own for what it keeps or hands back.
            auto text = [&](int32_t index) { return isText(function->params[(size_t)index].second); };
            auto keep = [&](const IrExpr& value) {
                std::optional<int32_t> index = parameter(value);
                if (!index) index = wholeTuple(value);
                if (!index || text(*index)) return;
                if (found.add(*index)) changed = true;
            };
            // A place that holds a `Copy` value has a copy of its own: what the caller lent is still the caller's.
            auto store = [&](const IrExpr& value) {
                std::optional<int32_t> index = is<IrExprVar>(value) ? parameter(value) : std::nullopt;
                if (!index || !copied(function->params[(size_t)*index].second)) keep(value);
            };
            // The type of a closure does not say that what it answers is a borrow, so an answer that may show
            // a part of what the closure was given keeps all of that.
            bool untold = context.closures.contains(function->name);
            OrderedSet<std::string> ownLocals;
            std::function<bool(const IrExpr&)> standsAlone = [&](const IrExpr& value) -> bool {
                IrType type = presentType(typeOf(value));
                if (context.keepsNothing(type) || irIs<IrTypeNothing>(type) || copied(type)) return true;
                if (context.mayShow(type)) return false;
                switch (value.kind()) {
                    case IrExprKind::StructCtor:
                    case IrExprKind::ArrayLiteral:
                    case IrExprKind::TupleLit:
                        return true;
                    case IrExprKind::Var: return cast<IrExprVar>(value).name == "__null" || ownLocals.contains(cast<IrExprVar>(value).name) || parameter(value);
                    case IrExprKind::IfExpr: return standsAlone(cast<IrExprIfExpr>(value).thenExpr) && standsAlone(cast<IrExprIfExpr>(value).elseExpr);
                    case IrExprKind::NumCast: return standsAlone(cast<IrExprNumCast>(value).value);
                    case IrExprKind::Call: {
                        const IrExprCall& c = cast<IrExprCall>(value);
                        if (c.receiver) return false;
                        if (c.name == "__isolated" || c.name == "__take") return true;
                        const IrFunction* const* called = functions.get(c.name);
                        return called && !context.lends(**called);
                    }
                    default: return false;
                }
            };
            // What a `return` hands back: either branch of an `if` may be it.
            std::function<void(const IrExpr&)> handBack = [&](const IrExpr& value) {
                if (const IrExprIfExpr* e = as<IrExprIfExpr>(value)) {
                    handBack(e->thenExpr);
                    handBack(e->elseExpr);
                } else if (std::optional<int32_t> index = parameter(value)) {
                    if (!text(*index) && returnedHere.add(*index)) changed = true;
                } else if (wholeTuple(value)) {
                    keep(value);
                }
            };
            // Only its caller knows what a type parameter's value is, so one moved into a call that only looks at it is still the caller's to free.
            auto movedUnknown = [](const IrExpr& value) {
                const IrExprCall* moved = as<IrExprCall>(value);
                return moved && erased(typeOf(value)) && moved->name == "__take" && moved->args.size() == 1 && is<IrExprVar>(moved->args[0]);
            };
            std::function<void(const IrStmt&)> statement;
            std::function<void(const IrExpr&)> visit = [&](const IrExpr& expr) {
                switch (expr.kind()) {
                    case IrExprKind::None: break;
                    case IrExprKind::Call: {
                        const IrExprCall& e = cast<IrExprCall>(expr);
                        const OrderedSet<int32_t>& kept = orEmpty(retained, e.name);
                        if (e.name == "__take" && e.args.size() == 1) {
                            const IrExprVar* whole = wholeOf(e.args[0]);
                            const int32_t* p = whole ? parameters.get(whole->name) : nullptr;
                            if (p) emptied.getOrPut(function->name, {}).add(*p);
                        }
                        // A function value is lent a `Copy` pack, and may keep anything else some closure of the program does.
                        const IrTypeFunction* closure = e.receiver ? irAs<IrTypeFunction>(typeOf(e.receiver)) : nullptr;
                        for (size_t i = 0; i < e.args.size(); i++) {
                            bool lentToClosure = closure && i < closure->params.size() && lentByValue(closure->params[i], copied);
                            bool lookedAt = closure ? context.noneOf(*closure, (int32_t)i, retained) && context.noneOf(*closure, (int32_t)i, returnedBy)
                                                    : functions.contains(e.name) && !kept.contains((int32_t)i) && !orEmpty(returnedBy, e.name).contains((int32_t)i);
                            if (lookedAt && movedUnknown(e.args[i])) continue;
                            bool indirect = e.receiver && !lentToClosure && !lookedAt;
                            // `alloc^ args` takes the elements out of the array, and leaves the array.
                            bool emptied = e.name == "__alloc" && irIs<IrTypeArray>(typeOf(e.args[i]));
                            // A part moved out of a tuple leaves the tuple with the caller.
                            bool part = e.name == "__take" && is<IrExprTupleAccess>(e.args[i]);
                            bool held = indirect || kept.contains((int32_t)i) || (keptByIntrinsic(e.name, i) && !emptied && !part);
                            const IrFunction* const* called = functions.get(e.name);
                            bool unknown = called && i < (*called)->params.size() && erased((*called)->params[i].second);
                            if (held && !copiedTake(e)) unknown ? store(e.args[i]) : keep(e.args[i]);
                            visit(e.args[i]);
                        }
                        visit(e.receiver);
                        break;
                    }
                    case IrExprKind::MethodCall: {
                        const IrExprMethodCall& e = cast<IrExprMethodCall>(expr);
                        if (stores(e)) {
                            for (const IrExpr& a : e.args) store(a);
                        }
                        visit(e.target);
                        for (size_t i = 0; i < e.args.size(); i++) {
                            if (movedUnknown(e.args[i]) && context.memberOnlyLooks(typeOf(e.target), e.name, (int32_t)i, retained, returnedBy)) continue;
                            visit(e.args[i]);
                        }
                        break;
                    }
                    case IrExprKind::StructCtor:
                        for (const IrExpr& a : cast<IrExprStructCtor>(expr).args) store(a), visit(a);
                        break;
                    case IrExprKind::ArrayLiteral:
                        for (const IrExpr& a : cast<IrExprArrayLiteral>(expr).elements) store(a), visit(a);
                        break;
                    case IrExprKind::SetLit:
                        for (const IrExpr& a : cast<IrExprSetLit>(expr).elements) store(a), visit(a);
                        break;
                    case IrExprKind::TupleLit:
                        for (const IrExpr& a : cast<IrExprTupleLit>(expr).elements) store(a), visit(a);
                        break;
                    case IrExprKind::MapLit:
                        for (const auto& [k, v] : cast<IrExprMapLit>(expr).entries) {
                            store(k);
                            store(v);
                            visit(k);
                            visit(v);
                        }
                        break;
                    case IrExprKind::Binary:
                        visit(cast<IrExprBinary>(expr).left);
                        visit(cast<IrExprBinary>(expr).right);
                        break;
                    case IrExprKind::Unary: visit(cast<IrExprUnary>(expr).operand); break;
                    case IrExprKind::Member: visit(cast<IrExprMember>(expr).target); break;
                    case IrExprKind::Index:
                        visit(cast<IrExprIndex>(expr).target);
                        visit(cast<IrExprIndex>(expr).index);
                        break;
                    case IrExprKind::IfExpr: {
                        const IrExprIfExpr& e = cast<IrExprIfExpr>(expr);
                        visit(e.condition);
                        visit(e.thenExpr);
                        visit(e.elseExpr);
                        break;
                    }
                    case IrExprKind::CatchExpr:
                        visit(cast<IrExprCatchExpr>(expr).expr);
                        visit(cast<IrExprCatchExpr>(expr).fallback);
                        break;
                    case IrExprKind::NumCast: visit(cast<IrExprNumCast>(expr).value); break;
                    case IrExprKind::Await: visit(cast<IrExprAwait>(expr).value); break;
                    case IrExprKind::StringTemplate:
                        for (const IrTemplatePart& p : cast<IrExprStringTemplate>(expr).parts) visit(p.expr);
                        break;
                    case IrExprKind::VariantLit:
                        for (const IrExpr& a : cast<IrExprVariantLit>(expr).elements) visit(a);
                        break;
                    case IrExprKind::TupleAccess: visit(cast<IrExprTupleAccess>(expr).target); break;
                    case IrExprKind::EnumToString: visit(cast<IrExprEnumToString>(expr).value); break;
                    case IrExprKind::Spread: visit(cast<IrExprSpread>(expr).array); break;
                    // A closure that names a parameter holds it for as long as the closure lives.
                    case IrExprKind::Lambda: {
                        const IrExprLambda& e = cast<IrExprLambda>(expr);
                        OrderedSet<std::string> names = IrOptimizer().referencedNames(e.body);
                        for (const std::string& n : e.byRefCaptures) names.add(n);
                        for (const std::string& n : e.valueCaptures) names.add(n);
                        for (const auto& [n, v] : e.captureInitializers) names.add(n);
                        for (const std::string& n : names) {
                            IrExprVar var{n, IrTypes::any()};
                            e.captureInitializers.contains(n) ? store(IrExpr(&var)) : keep(IrExpr(&var));
                        }
                        for (const IrStmt& s : e.body) statement(s);
                        break;
                    }
                    default:
                        break;
                }
            };
            // A binding that owns its value and starts as a parameter has taken the parameter over.
            auto declare = [&](const std::string& name, const IrExpr& initializer, bool owns) {
                std::optional<int32_t> p = is<IrExprVar>(initializer) && !owns ? parameter(initializer) : std::nullopt;
                if (is<IrExprVar>(initializer) && !owns) {
                    if (p) aliases.set(name, *p);
                } else {
                    keep(initializer);
                }
                if (owns) ownLocals.add(name);
                visit(initializer);
            };
            auto stmtsOf = [&](const std::vector<IrStmt>& body) {
                for (const IrStmt& s : body) statement(s);
            };
            statement = [&](const IrStmt& stmt) {
                switch (stmt.kind()) {
                    case IrStmtKind::VarDecl: {
                        const IrStmtVarDecl& s = cast<IrStmtVarDecl>(stmt);
                        declare(s.name, s.initializer, s.ownsValue);
                        break;
                    }
                    case IrStmtKind::FinDecl: {
                        const IrStmtFinDecl& s = cast<IrStmtFinDecl>(stmt);
                        declare(s.name, s.initializer, s.ownsValue);
                        break;
                    }
                    case IrStmtKind::LetDecl: {
                        const IrStmtLetDecl& s = cast<IrStmtLetDecl>(stmt);
                        declare(s.name, s.initializer, s.ownsValue);
                        break;
                    }
                    case IrStmtKind::Assignment:
                        store(cast<IrStmtAssignment>(stmt).value);
                        visit(cast<IrStmtAssignment>(stmt).value);
                        break;
                    case IrStmtKind::IndexAssign: {
                        const IrStmtIndexAssign& s = cast<IrStmtIndexAssign>(stmt);
                        store(s.value);
                        visit(s.target);
                        visit(s.index);
                        visit(s.value);
                        break;
                    }
                    case IrStmtKind::MemberAssign: {
                        const IrStmtMemberAssign& s = cast<IrStmtMemberAssign>(stmt);
                        store(s.value);
                        visit(s.target);
                        visit(s.value);
                        break;
                    }
                    case IrStmtKind::Return: {
                        const IrExpr& value = cast<IrStmtReturn>(stmt).value;
                        handBack(value);
                        if (untold && value && !standsAlone(value)) {
                            for (size_t i = 0; i < function->params.size(); i++) {
                                if (!context.keepsNothing(function->params[i].second) && found.add((int32_t)i)) changed = true;
                            }
                        }
                        visit(value);
                        break;
                    }
                    case IrStmtKind::Throw:
                        keep(cast<IrStmtThrow>(stmt).value);
                        visit(cast<IrStmtThrow>(stmt).value);
                        break;
                    case IrStmtKind::ExprStmt: visit(cast<IrStmtExprStmt>(stmt).expr); break;
                    case IrStmtKind::Assert:
                        visit(cast<IrStmtAssert>(stmt).condition);
                        visit(cast<IrStmtAssert>(stmt).message);
                        break;
                    case IrStmtKind::Trace: {
                        const IrStmtTrace& s = cast<IrStmtTrace>(stmt);
                        visit(s.level);
                        visit(s.message);
                        visit(s.displayLevel);
                        break;
                    }
                    case IrStmtKind::Exchange:
                        visit(cast<IrStmtExchange>(stmt).left);
                        visit(cast<IrStmtExchange>(stmt).right);
                        break;
                    case IrStmtKind::Yield: visit(cast<IrStmtYield>(stmt).value); break;
                    case IrStmtKind::Scope: stmtsOf(cast<IrStmtScope>(stmt).body); break;
                    case IrStmtKind::If: {
                        const IrStmtIf& s = cast<IrStmtIf>(stmt);
                        visit(s.condition);
                        stmtsOf(s.thenBranch);
                        if (s.elseBranch) stmtsOf(*s.elseBranch);
                        break;
                    }
                    case IrStmtKind::While:
                        visit(cast<IrStmtWhile>(stmt).condition);
                        stmtsOf(cast<IrStmtWhile>(stmt).body);
                        break;
                    case IrStmtKind::For: {
                        const IrStmtFor& s = cast<IrStmtFor>(stmt);
                        visit(s.start);
                        visit(s.end);
                        visit(s.step);
                        stmtsOf(s.body);
                        break;
                    }
                    case IrStmtKind::ForEach:
                        visit(cast<IrStmtForEach>(stmt).iterable);
                        stmtsOf(cast<IrStmtForEach>(stmt).body);
                        break;
                    case IrStmtKind::Loop: stmtsOf(cast<IrStmtLoop>(stmt).body); break;
                    case IrStmtKind::When: {
                        const IrStmtWhen& s = cast<IrStmtWhen>(stmt);
                        visit(s.scrutinee);
                        for (const IrWhenBranch& b : s.branches) {
                            for (const IrExpr& p : b.patterns) visit(p);
                            stmtsOf(b.body);
                        }
                        if (s.elseBranch) stmtsOf(*s.elseBranch);
                        break;
                    }
                    case IrStmtKind::Try: {
                        const IrStmtTry& s = cast<IrStmtTry>(stmt);
                        stmtsOf(s.body);
                        if (s.catchBody) stmtsOf(*s.catchBody);
                        break;
                    }
                    case IrStmtKind::Defer: stmtsOf(cast<IrStmtDefer>(stmt).body); break;
                    default:
                        break;
                }
            };
            stmtsOf(function->body);
        }
    }
    return {retained, returnedBy};
}

/** [a] followed by what [b] adds. */
OrderedSet<int32_t> unionOf(const OrderedSet<int32_t>& a, const OrderedSet<int32_t>& b) {
    OrderedSet<int32_t> out = a;
    for (int32_t i : b) out.add(i);
    return out;
}

/** By-value parameters each function keeps beyond the call (kept or returned). */
IndexSets retainedParameters(const Functions& functions, const IndexSets& kept, const IndexSets& returned) {
    IndexSets out;
    for (const auto& [name, f] : functions) out.set(name, unionOf(*kept.get(name), *returned.get(name)));
    return out;
}

/** The by-value parameters each function only hands back. */
IndexSets returnedOnlyParameters(const Functions& functions, const IndexSets& kept, const IndexSets& returned) {
    IndexSets out;
    for (const auto& [name, f] : functions) {
        OrderedSet<int32_t> only;
        const OrderedSet<int32_t>& k = *kept.get(name);
        for (int32_t i : *returned.get(name)) {
            if (!k.contains(i)) only.add(i);
        }
        out.set(name, only);
    }
    return out;
}

/** The by-value `Copy` parameters [function] does not own: the call site lends its own value. */
OrderedSet<std::string> borrowedCopies(const IrFunction& function, const Context& context) {
    OrderedSet<std::string> out;
    for (size_t i = 0; i < function.params.size(); i++) {
        const auto& [name, type] = function.params[i];
        // A constructor is given the value itself: a copy would leave what its fields hold with two owners.
        if (function.refParams.contains((int32_t)i) || function.shownParams.contains((int32_t)i) || (i == 0 && function.fillsFirst)) continue;
        if (!context.ownsParameter(function, (int32_t)i) && lentByValue(type, context.copied)) out.add(name);
    }
    return out;
}

/** Whether [stmts] name [name] anywhere. */
bool mentions(const std::vector<IrStmt>& stmts, const std::string& name) { return IrOptimizer().referencedNames(stmts).contains(name); }

bool mentions(Arena& arena, const IrExpr& expr, const std::string& name) {
    return expr && mentions(std::vector<IrStmt>{make(arena, IrStmtExprStmt{expr})}, name);
}

/**
 * Whether [expr] lets parameter [name] go only through `__take(name)`: any
 * other mention reads it where nothing keeps it ([read] - the value is lent
 * there, not handed on).
 */
bool onlyTaken(Arena& arena, const IrExpr& expr, const std::string& name, const IndexSets& retained, bool read) {
    if (!expr) return true;
    auto readAll = [&](const std::vector<IrExpr>& all, bool asRead) {
        for (const IrExpr& e : all) {
            if (!onlyTaken(arena, e, name, retained, asRead)) return false;
        }
        return true;
    };
    switch (expr.kind()) {
        case IrExprKind::Var: return read || cast<IrExprVar>(expr).name != name;
        case IrExprKind::Call: {
            const IrExprCall& c = cast<IrExprCall>(expr);
            if (c.name == "__take" && c.args.size() == 1) {
                if (const IrExprVar* v = as<IrExprVar>(c.args[0]); v && v->name == name) return true;
            }
            // A function value may keep whatever it is given.
            bool indirect = (bool)c.receiver;
            for (size_t i = 0; i < c.args.size(); i++) {
                bool lent = !indirect && !orEmpty(retained, c.name).contains((int32_t)i) && !keptByIntrinsic(c.name, i);
                if (!onlyTaken(arena, c.args[i], name, retained, lent)) return false;
            }
            return onlyTaken(arena, c.receiver, name, retained, true);
        }
        case IrExprKind::MethodCall: {
            const IrExprMethodCall& m = cast<IrExprMethodCall>(expr);
            return onlyTaken(arena, m.target, name, retained, true) && readAll(m.args, !stores(m));
        }
        case IrExprKind::Binary:
            return onlyTaken(arena, cast<IrExprBinary>(expr).left, name, retained, true) &&
                   onlyTaken(arena, cast<IrExprBinary>(expr).right, name, retained, true);
        case IrExprKind::Unary: return onlyTaken(arena, cast<IrExprUnary>(expr).operand, name, retained, true);
        case IrExprKind::Member: return onlyTaken(arena, cast<IrExprMember>(expr).target, name, retained, true);
        case IrExprKind::Index:
            return onlyTaken(arena, cast<IrExprIndex>(expr).target, name, retained, true) &&
                   onlyTaken(arena, cast<IrExprIndex>(expr).index, name, retained, true);
        case IrExprKind::NumCast: return onlyTaken(arena, cast<IrExprNumCast>(expr).value, name, retained, read);
        case IrExprKind::StringTemplate:
            for (const IrTemplatePart& part : cast<IrExprStringTemplate>(expr).parts) {
                if (!part.isLiteral && !onlyTaken(arena, part.expr, name, retained, true)) return false;
            }
            return true;
        // What a value is built of, it keeps.
        case IrExprKind::StructCtor: return readAll(cast<IrExprStructCtor>(expr).args, false);
        case IrExprKind::ArrayLiteral: return readAll(cast<IrExprArrayLiteral>(expr).elements, false);
        case IrExprKind::TupleLit: return readAll(cast<IrExprTupleLit>(expr).elements, false);
        case IrExprKind::VariantLit: return readAll(cast<IrExprVariantLit>(expr).elements, false);
        case IrExprKind::IfExpr: {
            const IrExprIfExpr& e = cast<IrExprIfExpr>(expr);
            return onlyTaken(arena, e.condition, name, retained, true) && onlyTaken(arena, e.thenExpr, name, retained, read) &&
                   onlyTaken(arena, e.elseExpr, name, retained, read);
        }
        case IrExprKind::UnitLiteral:
        case IrExprKind::IntLiteral:
        case IrExprKind::DoubleLiteral:
        case IrExprKind::StringLiteral:
        case IrExprKind::EnumLiteral:
        case IrExprKind::BoolLiteral:
        case IrExprKind::CharLiteral:
            return true;
        default:
            // Captured, or anything else: only where it is not named at all.
            return !mentions(arena, expr, name);
    }
}

/** Whether every statement of [stmts] lets parameter [name] go only through `__take(name)` (onlyTaken). */
bool onlyTaken(Arena& arena, const std::vector<IrStmt>& stmts, const std::string& name, const IndexSets& retained) {
    auto expr = [&](const IrExpr& e, bool read) { return onlyTaken(arena, e, name, retained, read); };
    for (const IrStmt& stmt : stmts) {
        bool ok = true;
        switch (stmt.kind()) {
            case IrStmtKind::VarDecl: ok = expr(cast<IrStmtVarDecl>(stmt).initializer, false); break;
            case IrStmtKind::FinDecl: ok = expr(cast<IrStmtFinDecl>(stmt).initializer, false); break;
            case IrStmtKind::LetDecl: ok = expr(cast<IrStmtLetDecl>(stmt).initializer, false); break;
            case IrStmtKind::Assignment: ok = cast<IrStmtAssignment>(stmt).name != name && expr(cast<IrStmtAssignment>(stmt).value, false); break;
            case IrStmtKind::MemberAssign: {
                const IrStmtMemberAssign& s = cast<IrStmtMemberAssign>(stmt);
                ok = expr(s.target, true) && expr(s.value, false);
                break;
            }
            case IrStmtKind::IndexAssign: {
                const IrStmtIndexAssign& s = cast<IrStmtIndexAssign>(stmt);
                ok = expr(s.target, true) && expr(s.index, true) && expr(s.value, false);
                break;
            }
            case IrStmtKind::ExprStmt: ok = expr(cast<IrStmtExprStmt>(stmt).expr, true); break;
            case IrStmtKind::Return: ok = expr(cast<IrStmtReturn>(stmt).value, false); break;
            case IrStmtKind::Assert: ok = expr(cast<IrStmtAssert>(stmt).condition, true) && expr(cast<IrStmtAssert>(stmt).message, true); break;
            case IrStmtKind::Scope: ok = onlyTaken(arena, cast<IrStmtScope>(stmt).body, name, retained); break;
            case IrStmtKind::If: {
                const IrStmtIf& s = cast<IrStmtIf>(stmt);
                ok = expr(s.condition, true) && onlyTaken(arena, s.thenBranch, name, retained) &&
                     (!s.elseBranch || onlyTaken(arena, *s.elseBranch, name, retained));
                break;
            }
            case IrStmtKind::When: {
                const IrStmtWhen& s = cast<IrStmtWhen>(stmt);
                // A pattern that names a part of the case lends it out of what is asked about.
                bool lends = false;
                ok = !s.elseBranch || onlyTaken(arena, *s.elseBranch, name, retained);
                for (const IrWhenBranch& b : s.branches) {
                    for (const IrExpr& pattern : b.patterns) {
                        const IrExprSlotPattern* parts = as<IrExprSlotPattern>(pattern);
                        lends = lends || (parts && !parts->bindings.empty());
                        ok = ok && (parts || expr(pattern, true));
                    }
                    ok = ok && onlyTaken(arena, b.body, name, retained);
                }
                ok = ok && expr(s.scrutinee, !lends);
                break;
            }
            case IrStmtKind::While:
                ok = expr(cast<IrStmtWhile>(stmt).condition, true) && onlyTaken(arena, cast<IrStmtWhile>(stmt).body, name, retained);
                break;
            case IrStmtKind::For: {
                const IrStmtFor& s = cast<IrStmtFor>(stmt);
                ok = expr(s.start, true) && expr(s.end, true) && expr(s.step, true) && onlyTaken(arena, s.body, name, retained);
                break;
            }
            case IrStmtKind::Loop: ok = onlyTaken(arena, cast<IrStmtLoop>(stmt).body, name, retained); break;
            case IrStmtKind::Break:
            case IrStmtKind::Continue:
                break;
            default: ok = !mentions(std::vector<IrStmt>{stmt}, name); break;
        }
        if (!ok) return false;
    }
    return true;
}

/** Whether [stmt] takes parameter [name] in its own expressions, not in a block it holds. */
bool takesHere(const IrStmt& stmt, const std::string& name) {
    std::function<bool(const IrExpr&)> has = [&](const IrExpr& e) -> bool {
        if (!e) return false;
        if (const IrExprCall* c = as<IrExprCall>(e)) {
            if (c->name == "__take" && c->args.size() == 1) {
                if (const IrExprVar* v = as<IrExprVar>(c->args[0]); v && v->name == name) return true;
            }
            for (const IrExpr& a : c->args) {
                if (has(a)) return true;
            }
            return false;
        }
        if (const IrExprMethodCall* m = as<IrExprMethodCall>(e)) {
            for (const IrExpr& a : m->args) {
                if (has(a)) return true;
            }
            return has(m->target);
        }
        if (const IrExprNumCast* n = as<IrExprNumCast>(e)) return has(n->value);
        if (const IrExprBinary* b = as<IrExprBinary>(e)) return has(b->left);  // only the left side always runs
        return false;
    };
    switch (stmt.kind()) {
        case IrStmtKind::VarDecl: return has(cast<IrStmtVarDecl>(stmt).initializer);
        case IrStmtKind::FinDecl: return has(cast<IrStmtFinDecl>(stmt).initializer);
        case IrStmtKind::LetDecl: return has(cast<IrStmtLetDecl>(stmt).initializer);
        case IrStmtKind::Assignment: return has(cast<IrStmtAssignment>(stmt).value);
        case IrStmtKind::MemberAssign: return has(cast<IrStmtMemberAssign>(stmt).value);
        case IrStmtKind::IndexAssign: return has(cast<IrStmtIndexAssign>(stmt).value);
        case IrStmtKind::ExprStmt: return has(cast<IrStmtExprStmt>(stmt).expr);
        case IrStmtKind::Return: return has(cast<IrStmtReturn>(stmt).value);
        default: return false;
    }
}

/**
 * Whether some way out of [stmts], entered with parameter [name] not yet
 * taken, leaves it untaken: a `return` or `throw` before any take, or the end
 * of [stmts] ([taken] says whether every path to it took it).
 */
bool leavesUntaken(Arena& arena, const std::vector<IrStmt>& stmts, const std::string& name, bool& taken) {
    taken = false;
    for (const IrStmt& stmt : stmts) {
        if (takesHere(stmt, name)) {
            taken = true;
            return false;
        }
        bool inner = false;
        switch (stmt.kind()) {
            case IrStmtKind::Return:
            case IrStmtKind::Throw:
                return true;
            case IrStmtKind::Scope:
                if (leavesUntaken(arena, cast<IrStmtScope>(stmt).body, name, inner)) return true;
                if (inner) {
                    taken = true;
                    return false;
                }
                break;
            case IrStmtKind::If: {
                const IrStmtIf& s = cast<IrStmtIf>(stmt);
                bool other = false;
                if (leavesUntaken(arena, s.thenBranch, name, inner)) return true;
                if (s.elseBranch && leavesUntaken(arena, *s.elseBranch, name, other)) return true;
                if (inner && s.elseBranch && other) {
                    taken = true;
                    return false;
                }
                break;
            }
            case IrStmtKind::When: {
                const IrStmtWhen& s = cast<IrStmtWhen>(stmt);
                bool every = s.elseBranch.has_value();
                for (const IrWhenBranch& b : s.branches) {
                    if (leavesUntaken(arena, b.body, name, inner)) return true;
                    every = every && inner;
                }
                if (s.elseBranch && leavesUntaken(arena, *s.elseBranch, name, inner)) return true;
                if (every && inner) {
                    taken = true;
                    return false;
                }
                break;
            }
            // A loop may run no time, or leave early: a take in it counts for nothing after.
            case IrStmtKind::While:
                if (leavesUntaken(arena, cast<IrStmtWhile>(stmt).body, name, inner)) return true;
                break;
            case IrStmtKind::For:
                if (leavesUntaken(arena, cast<IrStmtFor>(stmt).body, name, inner)) return true;
                break;
            case IrStmtKind::Loop:
                if (leavesUntaken(arena, cast<IrStmtLoop>(stmt).body, name, inner)) return true;
                break;
            default:
                break;
        }
    }
    return false;
}

/**
 * What [function], generic code, owes the erased parameters it owns - it keeps
 * them, letting each go only by taking it - on a way out that leaves one
 * untaken: `defer { __witness_drop(d, take param) }`, `d` its own hidden
 * `__drop_T` or its receiver's drop field. A parameter taken by then is null,
 * and destroys nothing.
 */
std::vector<IrStmt> releasedParameters(Arena& arena, const IrFunction& function, const Context& context, const IndexSets& kept) {
    std::vector<IrStmt> out;
    if (!context.dropping || function.heldParams.empty() || function.params.empty()) return out;
    const auto& [receiverName, receiverType] = function.params[0];
    const IrTypeNamed* owner = irAs<IrTypeNamed>(receiverType);
    const OrderedMap<std::string, IrField>* ownerFields = owner ? context.fields.get(owner->name) : nullptr;
    // A generic function's own type parameter is described by its hidden parameter; a member's pack's, by the receiver.
    auto descriptorOf = [&](size_t at, const std::string& drop) -> IrExpr {
        for (const auto& [name, type] : function.params) {
            if (name == drop) return make(arena, IrExprVar{name, type});
        }
        if (at == 0 || !ownerFields || !ownerFields->contains(drop)) return IrExpr{};
        return make(arena, IrExprMember{make(arena, IrExprVar{receiverName, receiverType}), drop, IrTypes::intType()});
    };
    for (size_t i = 0; i < function.params.size() && i < function.heldParams.size(); i++) {
        const std::string& param = function.heldParams[i];
        const auto& [name, type] = function.params[i];
        if (param.empty() || !irIs<IrTypeAny>(type) || function.refParams.contains((int32_t)i)) continue;
        IrExpr descriptor = descriptorOf(i, dropField(param));
        if (!descriptor) continue;
        if (!orEmpty(kept, function.name).contains((int32_t)i) || !onlyTaken(arena, function.body, name, context.retained)) continue;
        bool taken = false;
        if (!leavesUntaken(arena, function.body, name, taken) && taken) continue;
        IrExpr held = make(arena, IrExprCall{"__take", {make(arena, IrExprVar{name, type})}, type, {}});
        IrStmt release = make(arena, IrStmtExprStmt{make(arena, IrExprCall{"__witness_drop", {descriptor, held}, IrTypes::unit(), {}})});
        out.push_back(make(arena, IrStmtDefer{{release}}));
    }
    return out;
}

struct Frame {
    std::vector<IrExprVar*> owners;
    bool root = false;
    bool loop = false;
    std::optional<std::string> label;
    bool delayed = false;
    OrderedMap<std::string, IrExprVar*> aliases;
    /** Fields (`m.items`) a local declared here reads without owning. */
    OrderedSet<std::string> memberAliases;
};

/**
 * Whether what some locals show stays in their block. Each of [names] may show
 * a part of a value the block destroys at its end, so nothing read from one may
 * go where it could be looked at later: a result, a place outside, a closure.
 */
struct Shower {
    const Context& context;
    OrderedSet<std::string> names;

    bool stays(const std::vector<IrStmt>& stmts, size_t from = 0) {
        return std::all_of(stmts.begin() + (std::ptrdiff_t)from, stmts.end(), [&](const IrStmt& stmt) { return stays(stmt); });
    }

    bool stays(const std::optional<std::vector<IrStmt>>& stmts) { return !stmts || stays(*stmts); }

    bool stays(const IrStmt& stmt) {
        if (std::optional<IrRewriting::Local> local = IrRewriting::localOf(stmt)) {
            if (local->deferred) return !named(stmt);
            if (stays(local->initializer, false)) return true;
            names.add(local->name);
            return stays(local->initializer, true);
        }
        switch (stmt.kind()) {
            case IrStmtKind::Assignment: return stays(cast<IrStmtAssignment>(stmt).value, false);
            case IrStmtKind::MemberAssign: return stays(cast<IrStmtMemberAssign>(stmt).target, true) && stays(cast<IrStmtMemberAssign>(stmt).value, false);
            case IrStmtKind::IndexAssign: {
                const IrStmtIndexAssign& s = cast<IrStmtIndexAssign>(stmt);
                return stays(s.target, true) && stays(s.index, true) && stays(s.value, false);
            }
            case IrStmtKind::Return: return stays(cast<IrStmtReturn>(stmt).value, false);
            case IrStmtKind::ExprStmt: return stays(cast<IrStmtExprStmt>(stmt).expr, true);
            case IrStmtKind::Scope: return stays(cast<IrStmtScope>(stmt).body);
            case IrStmtKind::Assert: return stays(cast<IrStmtAssert>(stmt).condition, true) && stays(cast<IrStmtAssert>(stmt).message, true);
            case IrStmtKind::If: {
                const IrStmtIf& s = cast<IrStmtIf>(stmt);
                return stays(s.condition, true) && stays(s.thenBranch) && stays(s.elseBranch);
            }
            case IrStmtKind::While: return stays(cast<IrStmtWhile>(stmt).condition, true) && stays(cast<IrStmtWhile>(stmt).body);
            case IrStmtKind::Loop: return stays(cast<IrStmtLoop>(stmt).body);
            case IrStmtKind::For: {
                const IrStmtFor& s = cast<IrStmtFor>(stmt);
                return stays(s.start, true) && stays(s.end, true) && stays(s.step, true) && stays(s.body);
            }
            case IrStmtKind::ForEach: {
                const IrStmtForEach& s = cast<IrStmtForEach>(stmt);
                if (!stays(s.iterable, false)) names.add(s.elem);
                return stays(s.iterable, true) && stays(s.body);
            }
            case IrStmtKind::When: {
                const IrStmtWhen& s = cast<IrStmtWhen>(stmt);
                bool shown = !stays(s.scrutinee, false);
                for (const IrWhenBranch& branch : s.branches) {
                    for (const IrExpr& pattern : branch.patterns) {
                        const IrExprSlotPattern* known = as<IrExprSlotPattern>(pattern);
                        for (size_t i = 0; shown && known && i < known->bindings.size(); i++) names.add(known->bindings[i]);
                        if (!known && !stays(pattern, true)) return false;
                    }
                    if (!stays(branch.body)) return false;
                }
                return stays(s.scrutinee, true) && stays(s.elseBranch);
            }
            case IrStmtKind::Break:
            case IrStmtKind::Continue:
                return true;
            default: return !named(stmt);
        }
    }

    /** Whether nothing of what [names] show outlives [expr] but, where it is only [looked] at, its value. */
    bool stays(const IrExpr& expr, bool looked) {
        if (!expr) return true;
        looked = looked || context.keepsNothing(presentType(typeOf(expr)));
        switch (expr.kind()) {
            case IrExprKind::Var: return looked || !names.contains(cast<IrExprVar>(expr).name);
            case IrExprKind::Member: return stays(cast<IrExprMember>(expr).target, looked);
            case IrExprKind::TupleAccess: return stays(cast<IrExprTupleAccess>(expr).target, looked);
            case IrExprKind::Index: return stays(cast<IrExprIndex>(expr).target, looked) && stays(cast<IrExprIndex>(expr).index, true);
            case IrExprKind::NumCast: return stays(cast<IrExprNumCast>(expr).value, looked);
            case IrExprKind::Unary: return stays(cast<IrExprUnary>(expr).operand, true);
            case IrExprKind::Binary: return stays(cast<IrExprBinary>(expr).left, looked) && stays(cast<IrExprBinary>(expr).right, looked);
            case IrExprKind::IfExpr: {
                const IrExprIfExpr& e = cast<IrExprIfExpr>(expr);
                return stays(e.condition, true) && stays(e.thenExpr, looked) && stays(e.elseExpr, looked);
            }
            case IrExprKind::CatchExpr: return stays(cast<IrExprCatchExpr>(expr).expr, looked) && stays(cast<IrExprCatchExpr>(expr).fallback, looked);
            case IrExprKind::StringTemplate: {
                const std::vector<IrTemplatePart>& parts = cast<IrExprStringTemplate>(expr).parts;
                return std::all_of(parts.begin(), parts.end(), [&](const IrTemplatePart& part) { return part.isLiteral || stays(part.expr, true); });
            }
            case IrExprKind::Call: {
                const IrExprCall& c = cast<IrExprCall>(expr);
                const IrFunction* const* called = c.receiver ? nullptr : context.functions.get(c.name);
                bool copy = c.name == "__isolated";
                // One that changes something else of the caller's may put what it was lent there.
                bool answers = called && context.lends(**called);
                for (size_t i = 0; i < c.args.size(); i++) {
                    bool lent = called && ((*called)->refParams.contains((int32_t)i) || !orEmpty(context.retained, c.name).contains((int32_t)i));
                    if (!stays(c.args[i], copy ? looked : lent && (looked || !answers) && !storesElsewhere(**called, i))) return false;
                }
                return stays(c.receiver, true);
            }
            case IrExprKind::MethodCall: {
                const IrExprMethodCall& m = cast<IrExprMethodCall>(expr);
                return stays(m.target, looked) && std::all_of(m.args.begin(), m.args.end(), [&](const IrExpr& a) { return stays(a, false); });
            }
            default: return !named(expr);
        }
    }

    /** Whether [function] is lent something to change besides its parameter [index], where it could put what that one shows. */
    bool storesElsewhere(const IrFunction& function, size_t index) const {
        return std::any_of(function.exclusiveParams.begin(), function.exclusiveParams.end(), [&](int32_t i) {
            return (size_t)i != index && (size_t)i < function.params.size() && (erased(function.params[(size_t)i].second) || context.mayShow(function.params[(size_t)i].second));
        });
    }

    bool named(const IrStmt& stmt) const { return named(IrOptimizer().referencedNames({stmt})); }

    bool named(const IrExpr& expr) const {
        IrStmtExprStmt alone{expr};
        return named(IrStmt(&alone));
    }

    bool named(const OrderedSet<std::string>& all) const {
        return std::any_of(names.begin(), names.end(), [&](const std::string& name) { return all.contains(name); });
    }
};

/** How long a value a statement holds lives (Body::hold); Never: past the block, so the statement cannot hold it. */
enum class Until { Statement, Block, Never };

/**
 * borrowedReturn: the function returns `T&`, so a returned place stays its owner's.
 * borrowedCopies: `Copy` parameters lent by the call site; `take` of one copies it.
 * borrowParameters: the `&`/`!` parameters, a tuple of which is a view, not an owner.
 */
struct Body {
    Arena& arena;
    const Context& context;
    bool borrowedReturn = false;
    OrderedSet<std::string> borrowedCopies;
    OrderedSet<std::string> borrowParameters;
    /** The `x: T!` parameters: `x = value` puts [value] in the caller's place, whose old one is destroyed. */
    OrderedMap<std::string, IrType> callersPlaces;
    std::vector<std::shared_ptr<Frame>> frames;
    int32_t temporary = 0;
    /** The elements of the loops so far. */
    OrderedSet<std::string> walked;
    /** How many `defer` bodies hold the statements being lowered: a `defer` written there would never run. */
    int32_t deferred = 0;
    /** The locals of what the statement being lowered holds; [holding]: it can hold more. */
    std::vector<IrExprVar*> held;
    bool holding = false;
    /** The packs the statement being lowered builds around a value it holds, which a borrow field shows, until something only looks at them. */
    std::vector<IrExpr> showing;

    Body(Arena& arena, const Context& context, bool borrowedReturn = false, OrderedSet<std::string> borrowedCopies = {},
         OrderedSet<std::string> borrowParameters = {})
        : arena(arena), context(context), borrowedReturn(borrowedReturn), borrowedCopies(std::move(borrowedCopies)),
          borrowParameters(std::move(borrowParameters)) {}

    IrExpr call(const std::string& name, std::vector<IrExpr> args, IrType type) {
        if (!showing.empty() && (name == "__temporary" || name == "__held")) lookedAt(args.back());
        return make(arena, IrExprCall{name, std::move(args), type, {}});
    }

    // A closure may be called with a place just to read it, or with a
    // fresh value. Pass ownership with the argument so each invocation
    // can release exactly what it did not move, even across a package.
    OrderedMap<std::string, IrExpr> conditionalOwners;

    bool ownershipFlag(const IrTypeFunction& type, int32_t at) const {
        if (type.isForeign || at < 0 || (size_t)at >= type.params.size() || type.shared.contains(at) || type.exclusive.contains(at)) return false;
        const IrType& parameter = type.params[(size_t)at];
        return context.sees(presentType(parameter)) || (context.transferredByValue(parameter) && !leftToCaller(presentType(parameter)));
    }

    IrType withOwnershipFlags(const IrTypeFunction& type, size_t count) {
        IrTypeFunction extended = type;
        // The extra arguments follow the receivers, preserving all indices.
        extended.receivers.insert(extended.receivers.end(), count, IrTypes::boolean());
        return make(arena, std::move(extended));
    }

    OrderedMap<std::string, IrExpr> localDrops;

    IrStmt purge(const IrExpr& value) {
        if (const IrExprVar* local = as<IrExprVar>(value)) {
            if (const IrExpr* descriptor = localDrops.get(local->name)) {
                IrExpr taken = call("__take", {value}, local->type);
                return make(arena, IrStmtExprStmt{call("__witness_drop", {*descriptor, taken}, IrTypes::unit())});
            }
        }
        return make(arena, IrStmtExprStmt{call("__purge", {value}, IrTypes::unit())});
    }

    /**
     * `x = value` for an `x: T!` parameter. A pack is known to its owners by
     * its address, so the new one's fields go where the old one's are
     * (`__replace`); an array or an optional is its place's value, replaced as
     * an owning local's is.
     */
    void replaceCallers(const IrStmtAssignment& stmt, std::vector<IrStmt>& result) {
        const IrType& type = *callersPlaces.get(stmt.name);
        const IrTypeNullable* optional = irAs<IrTypeNullable>(type);
        const IrType& held = optional ? optional->inner : type;
        const IrTypeNamed* named = irAs<IrTypeNamed>(held);
        bool destroyed = context.loose(held);
        if (!destroyed || holdsErased(held)) {
            IrStmtAssignment kept = stmt;
            result.push_back(make(arena, std::move(kept)));
            return;
        }
        IrExpr place = make(arena, IrExprVar{stmt.name, type});
        if (!optional && named && context.fields.contains(named->name)) {
            result.push_back(make(arena, IrStmtExprStmt{call("__replace", {place, isolatedPlace(stmt.value)}, IrTypes::unit())}));
            return;
        }
        // Evaluate before dropping the old value.
        std::string name = "__owner_replace_" + std::to_string(temporary++);
        IrType given = typeOf(stmt.value);
        result.push_back(make(arena, IrStmtFinDecl{name, given, isolatedPlace(stmt.value)}));
        result.push_back(purge(place));
        IrStmtAssignment stored = stmt;
        stored.value = make(arena, IrExprVar{name, given});
        result.push_back(make(arena, std::move(stored)));
    }

    /** Whether an element of [type] taken out of an array and dropped has something to destroy; an enum, or a number, has not. */
    bool destroysDiscarded(const IrType& type) const {
        const IrTypeNullable* optional = irAs<IrTypeNullable>(type);
        const IrType& held = optional ? optional->inner : type;
        if (const IrTypeNamed* named = irAs<IrTypeNamed>(held)) return !context.choices.contains(named->name);
        return allocates(held, context.fields) || irIs<IrTypePointer>(held) || irIs<IrTypeFunction>(held);
    }

    /** An array of a type parameter's values: what destroying one means is known only where the type is. */
    static bool holdsErased(const IrType& type) {
        const IrTypeArray* array = irAs<IrTypeArray>(type);
        return array && erased(array->element);
    }

    /**
     * `for each in world.near(place)`: the array made for the loop goes with it.
     * And `take each` empties the element's own slot, in whatever array is
     * walked, or it would have two owners. [written] where neither is so.
     */
    IrStmt ownedWalk(const IrStmtForEach& walk, const IrStmt& written) {
        IrType type = typeOf(walk.iterable);
        const IrTypeArray* array = irAs<IrTypeArray>(type);
        if (!array) return written;
        // `for each in shelf().items`: so does a part taken out of a value made for it.
        bool made = walk.ownsIterable || (!purePlace(walk.iterable) && freshArgument(expression(walk.iterable)));
        if (!made && !purePlace(walk.iterable)) return written;
        std::string number = std::to_string(temporary++);
        IrExpr walked = made ? IrExpr(make(arena, IrExprVar{"__owner_walk_" + number, type})) : walk.iterable;
        IrStmtForEach loop = walk;
        loop.iterable = walked;
        loop.ownsIterable = false;
        std::string index = walk.indexName.value_or("__owner_at_" + number);
        bool taken = false;
        auto takenSlot = [&](const IrExpr& e) -> IrExpr {
            const IrExprCall* c = as<IrExprCall>(e);
            const IrExprVar* place = c && c->name == "__take" && c->args.size() == 1 ? as<IrExprVar>(c->args[0]) : nullptr;
            if (!place || place->name != walk.elem || irIs<IrTypeFunction>(place->type)) return IrExpr{};
            taken = true;
            IrExpr slot = make(arena, IrExprIndex{walked, make(arena, IrExprVar{index, IrTypes::intType()}), array->element});
            return call("__take", {slot}, c->type);
        };
        IrRewriting::Rewriter rewriter{arena, [&](const IrExpr& e) -> IrExpr {
            const IrExprLambda* lambda = as<IrExprLambda>(e);
            if (!lambda) return takenSlot(e);
            // A closure may take the element for its own; what its body names is its captures.
            IrExprLambda closure = *lambda;
            for (auto& [_, initial] : closure.captureInitializers.entries) {
                if (IrExpr slot = takenSlot(initial)) initial = slot;
            }
            return make(arena, std::move(closure));
        }, {}, {}, {}};
        std::vector<IrStmt> body = rewriter.all(walk.body);
        if (rewriter.refused) return written;
        if (taken) {
            loop.body = std::move(body);
            loop.indexName = index;
        }
        if (!made) return taken ? IrStmt(make(arena, std::move(loop))) : written;
        IrStmtFinDecl owner{"__owner_walk_" + number, type, walk.iterable};
        owner.ownsValue = true;
        return make(arena, IrStmtScope{{make(arena, std::move(owner)), make(arena, std::move(loop))}});
    }

    std::vector<IrStmt> cleanup(const std::vector<std::shared_ptr<Frame>>& of) {
        std::vector<IrStmt> out;
        for (size_t f = of.size(); f-- > 0;) {
            if (of[f]->delayed) continue;
            for (size_t o = of[f]->owners.size(); o-- > 0;) out.push_back(purge(IrExpr(of[f]->owners[o])));
        }
        return out;
    }

    std::vector<std::shared_ptr<Frame>> nonRootFrames() const {
        std::vector<std::shared_ptr<Frame>> out;
        for (const auto& f : frames) {
            if (!f->root) out.push_back(f);
        }
        return out;
    }

    IrExprVar* owned(const std::string& name) const {
        for (size_t f = frames.size(); f-- > 0;) {
            for (IrExprVar* owner : frames[f]->owners) {
                if (owner->name == name) return owner;
            }
        }
        return nullptr;
    }

    IrExprVar* origin(const IrExprVar& value) const {
        if (IrExprVar* o = owned(value.name)) return o;
        for (size_t f = frames.size(); f-- > 0;) {
            if (IrExprVar* const* a = frames[f]->aliases.get(value.name)) return *a;
        }
        return nullptr;
    }

    /**
     * [value], made for something that goes on being read after the call it is
     * given to: a part a call lends of it, or a field or an element that cannot
     * leave it. `__held(local, value)` is the value, put in a local of the
     * statement's own where it is evaluated, so one that is never reached is
     * never made. The statement says how long the local lives ([heldUntil]).
     */
    IrExpr hold(const IrExpr& value) {
        IrType type = typeOf(value);
        if (!holding || holdsErased(presentType(type))) return value;
        IrType place = irIs<IrTypeNullable>(type) ? type : IrType(make(arena, IrTypeNullable{type}));
        IrExprVar* local = make(arena, IrExprVar{"__owner_held_" + std::to_string(temporary++), place});
        held.push_back(local);
        return call("__held", {IrExpr(local), value}, type);
    }

    /**
     * [value], which its reader only looks at, with what is made for it held: all
     * of it, what a field or an element is read out of, or a side of a choice
     * whose other side is a place.
     */
    IrExpr holdMade(const IrExpr& value) {
        if (freshArgument(value)) return hold(value);
        auto whole = [this](const IrExpr& read) { return madeToBeRead(read) ? hold(read) : holdMade(read); };
        switch (value.kind()) {
            case IrExprKind::Member: {
                IrExprMember c = cast<IrExprMember>(value);
                c.target = whole(c.target);
                return same(c.target, cast<IrExprMember>(value).target) ? value : make(arena, std::move(c));
            }
            case IrExprKind::Index: {
                IrExprIndex c = cast<IrExprIndex>(value);
                c.target = whole(c.target);
                return same(c.target, cast<IrExprIndex>(value).target) ? value : make(arena, std::move(c));
            }
            case IrExprKind::NumCast: {
                IrExprNumCast c = cast<IrExprNumCast>(value);
                c.value = holdMade(c.value);
                return same(c.value, cast<IrExprNumCast>(value).value) ? value : make(arena, std::move(c));
            }
            case IrExprKind::IfExpr: {
                IrExprIfExpr c = cast<IrExprIfExpr>(value);
                c.thenExpr = holdMade(c.thenExpr);
                c.elseExpr = holdMade(c.elseExpr);
                return make(arena, std::move(c));
            }
            case IrExprKind::CatchExpr: {
                IrExprCatchExpr c = cast<IrExprCatchExpr>(value);
                c.expr = holdMade(c.expr);
                c.fallback = holdMade(c.fallback);
                return make(arena, std::move(c));
            }
            case IrExprKind::Call: {
                if (!coalescing(value)) return value;
                IrExprCall c = cast<IrExprCall>(value);
                for (IrExpr& side : c.args) side = holdMade(side);
                return make(arena, std::move(c));
            }
            default: return value;
        }
    }

    /** [value] goes when the statement is done with it, or before: a pack in it that shows a value the statement holds is not kept. */
    void lookedAt(const IrExpr& value) {
        if (const IrExprNumCast* seen = as<IrExprNumCast>(value)) return lookedAt(seen->value);
        if (const IrExprIfExpr* e = as<IrExprIfExpr>(value)) return lookedAt(e->thenExpr), lookedAt(e->elseExpr);
        if (const IrExprCatchExpr* e = as<IrExprCatchExpr>(value)) return lookedAt(e->expr), lookedAt(e->fallback);
        showing.erase(std::remove_if(showing.begin(), showing.end(), [&](const IrExpr& pack) { return same(pack, value); }), showing.end());
    }

    /** Whether [value] is surely new: of what a closure answers, only what every closure makes is. */
    bool madeHere(const IrExpr& value) {
        if (const IrExprNumCast* seen = as<IrExprNumCast>(value)) return madeHere(seen->value);
        if (const IrExprIfExpr* e = as<IrExprIfExpr>(value)) return madeHere(e->thenExpr) && madeHere(e->elseExpr);
        if (const IrExprCatchExpr* e = as<IrExprCatchExpr>(value)) return madeHere(e->expr) && madeHere(e->fallback);
        if (const IrExprCall* e = coalescing(value)) return madeHere(e->args[0]) && madeHere(e->args[1]);
        const IrExprCall* c = as<IrExprCall>(value);
        return c && c->receiver ? answersNew(*c) : newValue(value);
    }

    /** How long what [stmt] holds must live: a value it leaves behind may show a part of it. */
    Until heldUntil(const IrStmt& stmt, const std::vector<IrStmt>& stmts, size_t next) {
        std::optional<IrRewriting::Local> local = IrRewriting::localOf(stmt);
        if (local) lookedAt(local->initializer);
        if (!showing.empty()) return Until::Never;
        Until until = heldUntil(stmt);
        if (until != Until::Block || !local) return until;
        Shower shown{context, {}};
        shown.names.add(local->name);
        return shown.stays(stmts, next) ? until : Until::Never;
    }

    Until heldUntil(const IrStmt& stmt) {
        auto left = [&](const IrExpr& value, Until shown) {
            if (!value || context.keepsNothing(typeOf(value))) return Until::Statement;
            return madeHere(value) && !context.mayShow(typeOf(value)) ? Until::Statement : shown;
        };
        auto declared = [&](const auto& d) {
            if (d.lazy || d.reactiveLifetime) return Until::Never;
            return d.ownsValue && !context.mayShow(d.type) ? Until::Statement : left(d.initializer, Until::Block);
        };
        switch (stmt.kind()) {
            case IrStmtKind::VarDecl: return declared(cast<IrStmtVarDecl>(stmt));
            case IrStmtKind::FinDecl: return declared(cast<IrStmtFinDecl>(stmt));
            case IrStmtKind::LetDecl: return declared(cast<IrStmtLetDecl>(stmt));
            // The place it is stored in may outlive the block.
            case IrStmtKind::Assignment: return left(cast<IrStmtAssignment>(stmt).value, Until::Never);
            case IrStmtKind::MemberAssign: return left(cast<IrStmtMemberAssign>(stmt).value, Until::Never);
            case IrStmtKind::IndexAssign: return left(cast<IrStmtIndexAssign>(stmt).value, Until::Never);
            case IrStmtKind::Return: return borrowedReturn ? Until::Never : left(cast<IrStmtReturn>(stmt).value, Until::Never);
            case IrStmtKind::Throw: return left(cast<IrStmtThrow>(stmt).value, Until::Never);
            case IrStmtKind::Yield: return left(cast<IrStmtYield>(stmt).value, Until::Never);
            default: return Until::Statement;
        }
    }

    /** Whether [stmt] may leave its block before it is done: it returns, holds statements that may, or calls something that may fail. */
    bool leavesEarly(const IrStmt& stmt) const {
        switch (stmt.kind()) {
            case IrStmtKind::VarDecl:
            case IrStmtKind::FinDecl:
            case IrStmtKind::LetDecl:
            case IrStmtKind::Assignment:
            case IrStmtKind::MemberAssign:
            case IrStmtKind::IndexAssign:
            case IrStmtKind::ExprStmt:
                break;
            default: return true;
        }
        return mayFail(stmt);
    }

    template<class Node>
    bool mayFail(const Node& node) const {
        bool fails = false;
        IrRewriting::Rewriter look{arena, {}, {}, {}, {}};
        look.entersEffects = true;
        look.instead = [&](const IrExpr& e) -> IrExpr {
            const IrExprCall* c = as<IrExprCall>(e);
            const IrFunction* const* called = c ? context.functions.get(c->name) : nullptr;
            // A closure, or whoever implements a spec, may fail too.
            if (c && (c->receiver || (called && (*called)->isFailable))) fails = true;
            if (is<IrExprMethodCall>(e) || is<IrExprAwait>(e)) fails = true;
            return fails || is<IrExprLambda>(e) ? e : IrExpr{};
        };
        if constexpr (std::is_same_v<Node, IrStmt>) look.stmt(node);
        else look.expr(node);
        return fails || look.refused;
    }

    /** Frees what a statement held, now that it is done; one that left the block has freed it on its way. */
    void letGo(const std::vector<IrExprVar*>& kept, Frame& frame, std::vector<IrStmt>& result) {
        if (kept.empty()) return;
        bool left = result.back().kind() == IrStmtKind::Return || result.back().kind() == IrStmtKind::Throw;
        for (size_t i = kept.size(); i-- > 0;) {
            if (!left) result.push_back(purge(IrExpr(kept[i])));
            frame.owners.erase(std::find(frame.owners.begin(), frame.owners.end(), kept[i]));
        }
    }

    std::optional<std::vector<IrStmt>> lowerOpt(const std::optional<std::vector<IrStmt>>& stmts) {
        if (!stmts) return std::nullopt;
        return lower(*stmts);
    }

    /**
     * The variable that owns the error [caught] catches, given a name where the code gives none; none where no error owns
     * anything, or where the code may keep the error for longer than the `catch`.
     */
    std::vector<IrExprVar*> caughtOwner(IrStmtTry& caught) {
        if (!context.raisesValues) return {};
        if (!caught.catchName) caught.catchName = "__caught_" + std::to_string(temporary++);
        else if (outlives(*caught.catchName, *caught.catchBody)) return {};
        return {make(arena, IrExprVar{*caught.catchName, IrTypes::any()})};
    }

    /** Whether [code] does more with the erased [name] than look at it, hand it to a call, raise it or return it. */
    bool outlives(const std::string& name, const std::vector<IrStmt>& code) {
        int32_t seen = 0, passing = 0;
        bool kept = false;
        auto is_ = [&](const IrExpr& e) {
            const IrExprVar* v = as<IrExprVar>(e);
            return v && v->name == name;
        };
        auto passes = [&](const IrExpr& e) { passing += is_(e) ? 1 : 0; };
        IrRewriting::Rewriter reader{arena};
        reader.instead = [&](const IrExpr& e) -> IrExpr {
            if (is_(e)) seen++;
            if (const IrExprBinary* b = as<IrExprBinary>(e)) passes(b->left), passes(b->right);
            if (const IrExprMember* m = as<IrExprMember>(e)) {
                const IrExprNumCast* known = as<IrExprNumCast>(m->target);
                passes(known ? known->value : m->target);
            }
            if (const IrExprCall* c = as<IrExprCall>(e)) std::for_each(c->args.begin(), c->args.end(), passes);
            if (const IrExprEnumToString* named = as<IrExprEnumToString>(e)) passes(named->value);
            if (const IrExprStringTemplate* t = as<IrExprStringTemplate>(e)) {
                for (const IrTemplatePart& part : t->parts) {
                    if (!part.isLiteral) passes(part.expr);
                }
            }
            if (const IrExprLambda* lambda = as<IrExprLambda>(e)) {
                kept = kept || lambda->valueCaptures.contains(name) || lambda->byRefCaptures.contains(name);
                int32_t before = seen;
                reader.all(lambda->body);
                kept = kept || seen != before;
            }
            return IrExpr{};
        };
        reader.block = [&](std::vector<IrStmt> stmts) {
            for (const IrStmt& s : stmts) {
                if (const IrStmtWhen* w = as<IrStmtWhen>(s)) passes(w->scrutinee);
                if (const IrStmtThrow* t = as<IrStmtThrow>(s)) passes(t->value);
                if (const IrStmtReturn* r = as<IrStmtReturn>(s)) passes(r->value);
                // Another name for it, which the block ends too.
                if (const IrStmtFinDecl* f = as<IrStmtFinDecl>(s); f && is_(f->initializer) && !outlives(f->name, code)) passing++;
            }
            return stmts;
        };
        reader.all(code);
        return kept || reader.refused || seen != passing;
    }

    std::vector<IrStmt> lower(const std::vector<IrStmt>& stmts, bool root = false, bool loop = false,
                              const std::optional<std::string>& label = std::nullopt, const std::vector<IrExprVar*>& initialOwners = {}) {
        auto frame = std::make_shared<Frame>();
        frame->owners = initialOwners;
        frame->root = root;
        frame->loop = loop;
        frame->label = label;
        // What a `defer` may look at stays until the function ends, as it runs then.
        frame->delayed = !Deferred::in(stmts).empty();
        auto letsGo = [&](const IrStmt& release) { return make(arena, IrStmtDefer{{release}, false, false, !frame->delayed && !frame->root}); };
        frames.push_back(frame);
        std::vector<IrStmt> result;
        for (IrExprVar* owner : initialOwners) {
            IrStmt release = purge(IrExpr(owner));
            if (const IrExpr* flag = conditionalOwners.get(owner->name)) release = make(arena, IrStmtIf{*flag, {release}});
            result.push_back(letsGo(release));
        }
        for (size_t next = 0; next < stmts.size();) {
            const IrStmt& source = stmts[next++];
            const IrStmtForEach* walk = as<IrStmtForEach>(source);
            IrStmt written = walk ? ownedWalk(*walk, source) : source;
            held.clear();
            showing.clear();
            holding = true;
            IrStmt stmt = expressions(written);
            Until until = held.empty() ? Until::Statement : heldUntil(stmt, stmts, next);
            if (until == Until::Never) {
                holding = false;
                stmt = expressions(written);
            }
            std::vector<IrExprVar*> kept = until == Until::Never ? std::vector<IrExprVar*>{} : std::move(held);
            held.clear();
            showing.clear();
            holding = false;
            for (IrExprVar* local : kept) {
                IrStmtVarDecl place{local->name, local->type, make(arena, IrExprVar{"__null", IrTypes::any()})};
                place.ownsValue = true;
                result.push_back(make(arena, std::move(place)));
                frame->owners.push_back(local);
                if (deferred == 0 && (until == Until::Block || leavesEarly(stmt))) result.push_back(letsGo(purge(IrExpr(local))));
            }
            std::optional<std::pair<std::string, IrExpr>> alias;
            if (const IrStmtVarDecl* v = as<IrStmtVarDecl>(stmt)) alias = {{v->name, v->initializer}};
            else if (const IrStmtFinDecl* f = as<IrStmtFinDecl>(stmt)) alias = {{f->name, f->initializer}};
            else if (const IrStmtLetDecl* l = as<IrStmtLetDecl>(stmt)) alias = {{l->name, l->initializer}};
            if (alias) {
                if (const IrExprVar* var = as<IrExprVar>(alias->second)) {
                    if (IrExprVar* o = origin(*var)) frame->aliases.set(alias->first, o);
                }
                // A local read from a field (or an element of one) may share the field's value.
                if (std::optional<std::string> place = memberPlace(alias->second)) frame->memberAliases.add(*place);
            }
            IrExprVar* declaration = nullptr;
            // A lazy value nobody read was never made: the backends leave its place empty.
            auto owning = [&](const std::string& name, const IrType& type, bool ownsValue, bool reactive) {
                if (ownsValue && !reactive) declaration = make(arena, IrExprVar{name, type});
            };
            if (const IrStmtVarDecl* v = as<IrStmtVarDecl>(stmt)) {
                if (v->dropDescriptor && context.dropping) localDrops.set(v->name, v->dropDescriptor);
                owning(v->name, v->type, v->ownsValue && (!v->dropDescriptor || context.dropping), (bool)v->reactiveLifetime);
            } else if (const IrStmtFinDecl* f = as<IrStmtFinDecl>(stmt)) owning(f->name, f->type, f->ownsValue, (bool)f->reactiveLifetime);
            else if (const IrStmtLetDecl* l = as<IrStmtLetDecl>(stmt)) owning(l->name, l->type, l->ownsValue, (bool)l->reactiveLifetime);
            if (declaration) {
                const IrTypeFunction* fn = irAs<IrTypeFunction>(declaration->type);
                if (fn && fn->isForeign) declaration = nullptr;  // an address owns nothing
            }
            if (declaration) {
                result.push_back(stmt);
                frame->owners.push_back(declaration);
                // The registration also covers a failable call that leaves this lexical body early.
                // In a `defer` body the local goes only where its block ends.
                if (deferred == 0) result.push_back(letsGo(purge(IrExpr(declaration))));
                if (until == Until::Statement) letGo(kept, *frame, result);
                continue;
            }
            stmt = throughLent(stmt, result);
            switch (stmt.kind()) {
                case IrStmtKind::Return: {
                    const IrStmtReturn& s = cast<IrStmtReturn>(stmt);
                    IrExpr value = s.value ? moveOwnersIntoResult(s.value) : IrExpr{};
                    IrExpr transfer = value ? handedOver(value) : IrExpr{};
                    std::vector<IrStmt> nestedCleanup = cleanup(nonRootFrames());
                    if (transfer && (!same(transfer, s.value) || !nestedCleanup.empty())) {
                        std::string name = "__owner_return_" + std::to_string(temporary++);
                        IrType type = typeOf(transfer);
                        result.push_back(make(arena, IrStmtFinDecl{name, type, transfer}));
                        result.insert(result.end(), nestedCleanup.begin(), nestedCleanup.end());
                        result.push_back(make(arena, IrStmtReturn{make(arena, IrExprVar{name, type})}));
                    } else {
                        result.push_back(stmt);
                    }
                    break;
                }
                case IrStmtKind::Assignment: {
                    const IrStmtAssignment& s = cast<IrStmtAssignment>(stmt);
                    for (size_t f = frames.size(); f-- > 0;) {
                        if (frames[f]->aliases.contains(s.name)) {
                            frames[f]->aliases.remove(s.name);
                            break;
                        }
                    }
                    if (const IrExprVar* v = as<IrExprVar>(s.value)) {
                        if (IrExprVar* o = origin(*v)) frame->aliases.set(s.name, o);
                    }
                    IrExprVar* owner = owned(s.name);
                    if (!owner && callersPlaces.contains(s.name)) {
                        replaceCallers(s, result);
                    } else if (!owner) {
                        result.push_back(stmt);
                    } else {
                        // Evaluate before dropping the old value.
                        std::string name = "__owner_replace_" + std::to_string(temporary++);
                        IrType type = typeOf(s.value);
                        result.push_back(make(arena, IrStmtFinDecl{name, type, isolatedPlace(s.value)}));
                        result.push_back(purge(IrExpr(owner)));
                        IrStmtAssignment c = s;
                        c.value = make(arena, IrExprVar{name, type});
                        result.push_back(make(arena, std::move(c)));
                    }
                    break;
                }
                case IrStmtKind::MemberAssign: {
                    const IrStmtMemberAssign& s = cast<IrStmtMemberAssign>(stmt);
                    const IrField* field = nullptr;
                    if (const IrTypeNamed* named = irAs<IrTypeNamed>(typeOf(s.target))) {
                        if (const OrderedMap<std::string, IrField>* fs = context.fields.get(named->name)) field = fs->get(s.name);
                    }
                    IrType valueType = typeOf(s.value);
                    // `found[i].moved = …`: the element is looked up once, after the value was computed.
                    const IrExprIndex* element = as<IrExprIndex>(s.target);
                    bool known = element ? irIs<IrTypeArray>(typeOf(element->target)) && purePlace(element->target) && !aliasedElements(element->target)
                                         : purePlace(s.target) && !aliasedPlace(s.target, s.name);
                    bool replaces = field && field->ownsValue && context.loose(field->type) &&
                                    (isNull(s.value) || context.loose(valueType)) && known && newValue(s.value);
                    // A `T` the field holds is destroyed as the type its owner was built at.
                    const std::string* drop = field && field->ownsValue ? context.dropFor(typeOf(s.target), s.name) : nullptr;
                    bool releases = !replaces && drop && irIs<IrTypeAny>(presentType(field->type)) && known && ownValue(s.value);
                    if (!replaces && !releases) {
                        result.push_back(stmt);
                        break;
                    }
                    std::string number = std::to_string(temporary++);
                    IrStmtMemberAssign c = s;
                    // A null has nothing to work out first, and a variable of no known type would make it a value that is there.
                    if (!isNull(s.value)) {
                        c.value = make(arena, IrExprVar{"__member_replace_" + number, valueType});
                        result.push_back(make(arena, IrStmtFinDecl{"__member_replace_" + number, valueType, releases ? s.value : isolatedPlace(s.value)}));
                    }
                    if (element) {
                        IrType pack = typeOf(s.target);
                        c.target = make(arena, IrExprVar{"__member_owner_" + number, pack});
                        result.push_back(make(arena, IrStmtFinDecl{"__member_owner_" + number, pack, s.target}));
                    }
                    IrExpr old = make(arena, IrExprMember{c.target, s.name, field->type});
                    result.push_back(releases ? release(c.target, *drop, old) : purge(old));
                    result.push_back(make(arena, std::move(c)));
                    break;
                }
                case IrStmtKind::Break:
                case IrStmtKind::Continue: {
                    const std::optional<std::string>& target =
                        is<IrStmtBreak>(stmt) ? cast<IrStmtBreak>(stmt).label : cast<IrStmtContinue>(stmt).label;
                    int64_t index = -1;
                    for (size_t f = frames.size(); f-- > 0;) {
                        if (frames[f]->loop && (!target || target == frames[f]->label)) {
                            index = (int64_t)f;
                            break;
                        }
                    }
                    if (index >= 0) {
                        std::vector<std::shared_ptr<Frame>> tail(frames.begin() + index, frames.end());
                        std::vector<IrStmt> c = cleanup(tail);
                        result.insert(result.end(), c.begin(), c.end());
                    }
                    result.push_back(stmt);
                    break;
                }
                case IrStmtKind::Throw: {
                    const IrStmtThrow& s = cast<IrStmtThrow>(stmt);
                    std::vector<IrStmt> c = cleanup(nonRootFrames());
                    // The error is worked out while what it is made from is still there, and raised once the rest is gone.
                    bool made = is<IrExprStringLiteral>(s.value) || is<IrExprEnumLiteral>(s.value);
                    IrExpr error = c.empty() || made ? s.value : handedOver(moveOwnersIntoResult(s.value));
                    if (!c.empty() && !made) {
                        std::string name = "__raised_" + std::to_string(temporary++);
                        IrType type = typeOf(error);
                        result.push_back(make(arena, IrStmtFinDecl{name, type, error}));
                        error = make(arena, IrExprVar{name, type});
                    }
                    result.insert(result.end(), c.begin(), c.end());
                    result.push_back(same(error, s.value) ? stmt : IrStmt(make(arena, IrStmtThrow{error})));
                    break;
                }
                case IrStmtKind::ExprStmt: {
                    const IrExprMethodCall* call = as<IrExprMethodCall>(cast<IrStmtExprStmt>(stmt).expr);
                    const IrExprMethodCall* removed = call && takesOut(*call) ? call : nullptr;
                    if ((removed && destroysDiscarded(removed->type)) || (!removed && freshArgument(cast<IrStmtExprStmt>(stmt).expr))) {
                        result.push_back(purge(cast<IrStmtExprStmt>(stmt).expr));
                    } else if (std::vector<IrStmt> released = releaseDiscarded(cast<IrStmtExprStmt>(stmt).expr); !released.empty()) {
                        result.insert(result.end(), released.begin(), released.end());
                    } else {
                        result.push_back(stmt);
                    }
                    break;
                }
                case IrStmtKind::Scope: {
                    IrStmtScope c = cast<IrStmtScope>(stmt);
                    c.body = lower(c.body);
                    result.push_back(make(arena, std::move(c)));
                    break;
                }
                case IrStmtKind::If: {
                    IrStmtIf c = cast<IrStmtIf>(stmt);
                    c.thenBranch = lower(c.thenBranch);
                    c.elseBranch = lowerOpt(c.elseBranch);
                    result.push_back(make(arena, std::move(c)));
                    break;
                }
                case IrStmtKind::While: {
                    IrStmtWhile c = cast<IrStmtWhile>(stmt);
                    c.body = lower(c.body, false, true, c.label);
                    result.push_back(make(arena, std::move(c)));
                    break;
                }
                case IrStmtKind::For: {
                    IrStmtFor c = cast<IrStmtFor>(stmt);
                    c.body = lower(c.body, false, true, c.label);
                    result.push_back(make(arena, std::move(c)));
                    break;
                }
                case IrStmtKind::ForEach: {
                    IrStmtForEach c = cast<IrStmtForEach>(stmt);
                    walked.add(c.elem);
                    c.body = lower(c.body, false, true, c.label);
                    result.push_back(make(arena, std::move(c)));
                    break;
                }
                case IrStmtKind::Loop: {
                    IrStmtLoop c = cast<IrStmtLoop>(stmt);
                    c.body = lower(c.body, false, true, c.label);
                    result.push_back(make(arena, std::move(c)));
                    break;
                }
                case IrStmtKind::When: {
                    IrStmtWhen c = cast<IrStmtWhen>(stmt);
                    for (IrWhenBranch& b : c.branches) b.body = lower(b.body);
                    c.elseBranch = lowerOpt(c.elseBranch);
                    result.push_back(make(arena, std::move(c)));
                    break;
                }
                case IrStmtKind::Try: {
                    IrStmtTry c = cast<IrStmtTry>(stmt);
                    c.body = lower(c.body);
                    if (c.catchBody) {
                        std::vector<IrExprVar*> caught = caughtOwner(c);
                        c.catchBody = lower(*c.catchBody, false, false, std::nullopt, caught);
                    }
                    result.push_back(make(arena, std::move(c)));
                    break;
                }
                // The body runs as the function ends, once for each time the `defer` was reached.
                case IrStmtKind::Defer: {
                    IrStmtDefer c = cast<IrStmtDefer>(stmt);
                    deferred++;
                    c.body = lower(c.body);
                    deferred--;
                    result.push_back(make(arena, std::move(c)));
                    break;
                }
                case IrStmtKind::IndexAssign: {
                    // A slot of a buffer field that stores a `T`: the value it held goes,
                    // as the type the field's owner was built at.
                    const IrStmtIndexAssign& s = cast<IrStmtIndexAssign>(stmt);
                    const IrExprMember* buffer = as<IrExprMember>(s.target);
                    const std::string* drop = buffer ? context.dropFor(typeOf(buffer->target), buffer->name) : nullptr;
                    IrType bufferType = typeOf(s.target);
                    IrType element;
                    if (const IrTypePointer* p = irAs<IrTypePointer>(bufferType)) element = p->slot();
                    else if (const IrTypeArray* a = irAs<IrTypeArray>(bufferType)) element = a->element;
                    // TextCleanup retains a text initializer before the old slot is taken,
                    // including a literal, interpolation or a read of that same slot.
                    if (!drop || !element || !irIs<IrTypeAny>(element) || !purePlace(buffer->target) ||
                        (!ownValue(s.value) && !holdsText(s.value))) {
                        result.push_back(stmt);
                        break;
                    }
                    // The index and the value are evaluated once, before the old value goes.
                    std::string index = "__slot_index_" + std::to_string(temporary);
                    std::string value = "__slot_replace_" + std::to_string(temporary++);
                    IrType indexType = typeOf(s.index);
                    IrType valueType = typeOf(s.value);
                    result.push_back(make(arena, IrStmtFinDecl{index, indexType, s.index}));
                    result.push_back(make(arena, IrStmtFinDecl{value, valueType, s.value}));
                    IrExpr at = make(arena, IrExprVar{index, indexType});
                    result.push_back(release(buffer->target, *drop, make(arena, IrExprIndex{s.target, at, element})));
                    result.push_back(make(arena, IrStmtIndexAssign{s.target, at, make(arena, IrExprVar{value, valueType})}));
                    break;
                }
                default:
                    result.push_back(stmt);
                    break;
            }
            if (until == Until::Statement) letGo(kept, *frame, result);
        }
        if (!root) {
            std::vector<IrStmt> c = cleanup({frame});
            result.insert(result.end(), c.begin(), c.end());
        }
        frames.pop_back();
        return result;
    }

    IrStmt expressions(const IrStmt& stmt) {
        switch (stmt.kind()) {
            case IrStmtKind::VarDecl: {
                IrStmtVarDecl c = cast<IrStmtVarDecl>(stmt);
                c.initializer = expression(c.initializer);
                if (c.ownsValue) c.initializer = ownStart(c.initializer);
                else c.ownsValue = madeLoose(c.initializer);
                return make(arena, std::move(c));
            }
            case IrStmtKind::FinDecl: {
                IrStmtFinDecl c = cast<IrStmtFinDecl>(stmt);
                c.initializer = expression(c.initializer);
                if (c.ownsValue) c.initializer = ownStart(c.initializer);
                else c.ownsValue = madeLoose(c.initializer) || (lookedAtByCases(c.name) && givenAway(c.initializer));
                return make(arena, std::move(c));
            }
            case IrStmtKind::LetDecl: {
                IrStmtLetDecl c = cast<IrStmtLetDecl>(stmt);
                c.initializer = expression(c.initializer);
                if (c.ownsValue) c.initializer = ownStart(c.initializer);
                else c.ownsValue = madeLoose(c.initializer);
                return make(arena, std::move(c));
            }
            case IrStmtKind::Assignment: {
                IrStmtAssignment c = cast<IrStmtAssignment>(stmt);
                c.value = expression(c.value);
                return make(arena, std::move(c));
            }
            case IrStmtKind::Return: {
                IrStmtReturn c = cast<IrStmtReturn>(stmt);
                if (c.value) c.value = expression(c.value);
                return make(arena, std::move(c));
            }
            case IrStmtKind::ExprStmt: {
                IrStmtExprStmt c = cast<IrStmtExprStmt>(stmt);
                c.expr = expression(c.expr);
                return make(arena, std::move(c));
            }
            case IrStmtKind::If: {
                IrStmtIf c = cast<IrStmtIf>(stmt);
                c.condition = expression(c.condition);
                return make(arena, std::move(c));
            }
            case IrStmtKind::While: {
                IrStmtWhile c = cast<IrStmtWhile>(stmt);
                c.condition = expression(c.condition);
                return make(arena, std::move(c));
            }
            case IrStmtKind::ForEach: {
                IrStmtForEach c = cast<IrStmtForEach>(stmt);
                c.iterable = expression(c.iterable);
                return make(arena, std::move(c));
            }
            case IrStmtKind::For: {
                IrStmtFor c = cast<IrStmtFor>(stmt);
                c.start = expression(c.start);
                c.end = expression(c.end);
                if (c.step) c.step = expression(c.step);
                return make(arena, std::move(c));
            }
            case IrStmtKind::When: {
                IrStmtWhen c = cast<IrStmtWhen>(stmt);
                c.scrutinee = expression(c.scrutinee);
                if (givenAway(c.scrutinee)) c.scrutinee = hold(c.scrutinee);
                for (IrWhenBranch& b : c.branches) {
                    for (IrExpr& p : b.patterns) p = expression(p);
                }
                return make(arena, std::move(c));
            }
            case IrStmtKind::MemberAssign: {
                IrStmtMemberAssign c = cast<IrStmtMemberAssign>(stmt);
                c.target = expression(c.target);
                IrExpr value = expression(c.value);
                c.value = context.ownsField(typeOf(c.target), c.name) ? isolatedPlace(value) : value;
                return make(arena, std::move(c));
            }
            case IrStmtKind::IndexAssign: {
                IrStmtIndexAssign c = cast<IrStmtIndexAssign>(stmt);
                c.target = expression(c.target);
                c.index = expression(c.index);
                IrExpr value = expression(c.value);
                IrType targetType = typeOf(c.target);
                const IrTypeArray* array = irAs<IrTypeArray>(targetType);
                c.value = (array && !array->lent) || irIs<IrTypeMap>(targetType) ? isolatedPlace(value) : value;
                return make(arena, std::move(c));
            }
            case IrStmtKind::Throw: {
                IrStmtThrow c = cast<IrStmtThrow>(stmt);
                c.value = expression(c.value);
                return make(arena, std::move(c));
            }
            case IrStmtKind::Assert: {
                IrStmtAssert c = cast<IrStmtAssert>(stmt);
                c.condition = expression(c.condition);
                c.message = expression(c.message);
                return make(arena, std::move(c));
            }
            case IrStmtKind::Trace: {
                IrStmtTrace c = cast<IrStmtTrace>(stmt);
                c.level = expression(c.level);
                c.message = expression(c.message);
                c.displayLevel = expression(c.displayLevel);
                return make(arena, std::move(c));
            }
            case IrStmtKind::Exchange: {
                IrStmtExchange c = cast<IrStmtExchange>(stmt);
                c.left = expression(c.left);
                c.right = expression(c.right);
                return make(arena, std::move(c));
            }
            case IrStmtKind::Yield: {
                IrStmtYield c = cast<IrStmtYield>(stmt);
                c.value = expression(c.value);
                return make(arena, std::move(c));
            }
            default:
                return stmt;
        }
    }

    IrExpr expression(const IrExpr& expr, bool task = false) {
        // `Material(take color, 0.8)` where `color` is a lent `Copy` parameter:
        // what is taken is a copy of it.
        if (const IrExprCall* c = as<IrExprCall>(expr)) {
            if (c->name == "__take" && c->args.size() == 1) {
                if (const IrExprVar* place = as<IrExprVar>(c->args[0])) {
                    if (borrowedCopies.contains(place->name) && !owned(place->name)) return call("__isolated", {c->args[0]}, place->type);
                }
                // So is a part taken out of a lent tuple, which the caller still has.
                if (const IrExprVar* whole = wholeOf(c->args[0]); whole && borrowedCopies.contains(whole->name) && !owned(whole->name)) {
                    return isolatedPlace(c->args[0]);
                }
            }
            // `fin id = ids[2]`, where a pack's own `[]` makes the value: there is nothing to copy it from.
            if (c->name == "__isolated" && c->args.size() == 1) {
                const IrExprCall* made = as<IrExprCall>(c->args[0]);
                bool built = is<IrExprStructCtor>(c->args[0]) || is<IrExprArrayLiteral>(c->args[0]);
                if (built || (made && !made->receiver && (made->name == "__isolated" || context.fresh.contains(made->name)))) return expression(c->args[0]);
            }
        }
        return expressionOf(expr, task);
    }

    IrExpr expressionOf(const IrExpr& expr, bool task) {
        switch (expr.kind()) {
            case IrExprKind::Call: {
                IrExprCall c = cast<IrExprCall>(expr);
                // Marked for what holds it, which is no call: a field, an element, a part of a tuple.
                if (c.name == WITNESS_COPY) c.name = "__witness_clone";
                const IrFunction* const* calleeEntry = context.functions.get(c.name);
                const IrFunction* callee = calleeEntry ? *calleeEntry : nullptr;
                // A call through a function value: the closure's own type is all it says.
                const IrTypeFunction* closure = c.receiver && isClosure(typeOf(c.receiver)) ? irAs<IrTypeFunction>(typeOf(c.receiver)) : nullptr;
                std::vector<IrExpr> args;
                std::optional<size_t> lastFallible;
                for (size_t i = 0; i < c.args.size(); i++) {
                    int32_t at = (int32_t)i;
                    // A closure is lent its `Copy` values, and copies what it keeps.
                    bool kept = callee && !callee->refParams.contains(at) && orEmpty(context.retained, c.name).contains(at);
                    IrExpr argument = expression(copyIfKept(c.args[i], kept), c.name == "async");
                    IrType parameter = callee && i < callee->params.size() ? callee->params[i].second : IrType{};
                    // A pack seen through a spec at an erased parameter (the call binds its type
                    // parameter to the spec) is given as to a parameter of that spec, then seen again.
                    IrType seenAs;
                    if (const IrExprNumCast* view = as<IrExprNumCast>(argument);
                        view && parameter && erased(parameter) && context.seenThroughView(typeOf(view->value), view->type)) {
                        seenAs = view->type;
                        parameter = view->type;
                        argument = view->value;
                    }
                    IrType argumentType = typeOf(argument);
                    if ((callee || closure) && holdsText(argument) && !(callee && callee->refParams.contains(at)) && c.name != "async") {
                        bool unknown = closure || (parameter && !isText(parameter));
                        bool keeps = closure ? context.anyOf(*closure, at, context.retained) : unknown && orEmpty(context.retained, c.name).contains(at);
                        bool handedBack = closure ? !context.anyOf(*closure, at, context.kept) : orEmpty(context.returnedOnly, c.name).contains(at) && !callee->isTask;
                        args.push_back(givenText(argument, keeps, handedBack));
                    } else if (!callee && closure) {
                        args.push_back(givenToClosure(argument, *closure, at));
                    } else if (c.name == "__isCheck" && i == 0) {
                        args.push_back(holdMade(argument));
                    } else if (c.name == "__alloc" && irIs<IrTypeArray>(argumentType)) {
                        // The elements move into the block, which leaves an array made for it with nobody.
                        args.push_back(givenAway(argument) ? call("__temporary", {argument}, argumentType) : argument);
                    } else if (!callee) {
                        // `fromChars(toChars(text))`: a bridge function that borrows an array leaves it as it was.
                        const IrTopLevelExtern* const* bridge = context.bridges.get(c.name);
                        bool lent = bridge && (*bridge)->refParams.contains(at) && irIs<IrTypeArray>((*bridge)->params[i].second);
                        args.push_back(lent ? holdMade(argument) : argument);
                    } else if (callee->refParams.contains(at)) {
                        // A borrow cannot be kept, so a new allocation lent to one is freed after the call
                        // too - or once the statement is done, where the answer may show a part of it.
                        bool shared = !callee->exclusiveParams.contains(at);
                        bool chosen = mayMake(argument);
                        if (shared && !context.returnsBorrow(c.name) && parameter && irIs<IrTypeAny>(parameter) && IrTypes::crossesInCell(argumentType)) {
                            // So is the cell a 16-byte value crosses an erased borrow in.
                            args.push_back(call("__temporary", {make(arena, IrExprNumCast{argument, parameter})}, parameter));
                        } else if ((chosen || givenAway(argument)) && !(at == 0 && callee->fillsFirst)) {
                            IrExpr given = chosen ? isolatedPlace(argument) : argument;
                            args.push_back(shared && !context.lends(*callee) ? call("__temporary", {given}, argumentType) : hold(given));
                        } else {
                            args.push_back(at == 0 && callee->fillsFirst ? argument : holdMade(argument));
                        }
                    } else if (parameter && isClosure(presentType(parameter))) {
                        // The callee owns the closure it is given.
                        args.push_back(copyCallablePlace(argument));
                    } else if (callee->shownParams.contains(at) && freshArgument(argument) && context.lends(*callee)) {
                        args.push_back(hold(argument));
                    } else if (parameter && crossesInCell(argumentType, parameter) && c.name != "async") {
                        // A 16-byte value given to an erased parameter crosses in a cell of its own, and so does one given as an optional.
                        IrExpr cell = make(arena, IrExprNumCast{argument, parameter});
                        if (orEmpty(context.returnedOnly, c.name).contains(at)) {
                            args.push_back(call("__temporaryUnlessReturned", {cell}, parameter));
                        } else if (orEmpty(context.retained, c.name).contains(at)) {
                            args.push_back(argument);
                        } else {
                            args.push_back(call("__temporary", {cell}, parameter));
                        }
                    } else if (parameter && context.seenThroughView(argument, parameter) && !context.views->looksOnly(c.name, at)) {
                        // A task's result is no sign of what it will hand back.
                        bool handedBack = orEmpty(context.returnedOnly, c.name).contains(at) && !callee->isTask;
                        args.push_back(givenToView(argument, parameter, handedBack));
                    } else if (parameter && context.seenThroughView(argument, parameter) && context.views->changes(c.name, at) &&
                               !same(isolatedPlace(argument), argument)) {
                        // What the callee changes is a copy made for the call.
                        args.push_back(holdMade(isolatedPlace(argument)));
                    } else if (context.ownsParameter(*callee, at)) {
                        // The callee owns what it was given and destroys it.
                        if (!orEmpty(context.retained, c.name).contains(at) && !context.lends(*callee)) lookedAt(argument);
                        args.push_back(callee->isTask && lentByValue(parameter, context.copied) ? isolatedPlace(argument) : argument);
                    } else if (parameter && lentByValue(parameter, context.copied) && mayMake(argument)) {
                        args.push_back(call("__temporary", {isolatedPlace(argument)}, argumentType));
                    } else if (orEmpty(context.returnedOnly, c.name).contains(at) && c.name != "async" &&
                               (freshArgument(argument) || movedOut(argument, parameter))) {
                        args.push_back(call("__temporaryUnlessReturned", {argument}, argumentType));
                    } else if (parameter && (erased(parameter) || erasedTuple(parameter)) && orEmpty(context.retained, c.name).contains(at)) {
                        IrExpr given = isolatedPlace(argument);
                        // One only handed back goes after the call unless it is the result.
                        bool handedBack = givenAway(given) && orEmpty(context.returnedOnly, c.name).contains(at);
                        args.push_back(handedBack ? call("__temporaryUnlessReturned", {given}, argumentType) : given);
                    } else if (parameter && erasedTuple(parameter) && context.copied(argumentType) && !freshArgument(argument) &&
                               (callee->body.empty() || orEmpty(context.emptied, c.name).contains(at))) {
                        // Generic code may move the parts out of the tuple it is given: it is given one of its own.
                        args.push_back(call("__temporary", {isolatedPlace(argument)}, argumentType));
                    } else if (!orEmpty(context.retained, c.name).contains(at) && c.name != "async" &&
                               (freshArgument(argument) || movedOut(argument, parameter))) {
                        args.push_back(call("__temporary", {argument}, argumentType));
                    } else {
                        bool looked = parameter && !isClosure(parameter) && !orEmpty(context.retained, c.name).contains(at) && c.name != "async";
                        args.push_back(looked ? holdMade(argument) : argument);
                    }
                    if (callee && i + 1 < c.args.size() && !callee->refParams.contains(at) && givenAway(args.back())) {
                        // Until the last fallible argument the caller is still responsible
                        // for transfers. Past it no failure edge needs to keep a local.
                        if (!lastFallible) {
                            size_t last = c.args.size() - 1;
                            while (last > i && !mayFail(c.args[last])) --last;
                            lastFallible = last;
                        }
                        if (i < *lastFallible) {
                            c.transfers.resize(i + 1);
                            c.transfers[i] = true;
                        }
                    }
                    if (seenAs && !irEquals(typeOf(args.back()), seenAs)) args.back() = make(arena, IrExprNumCast{args.back(), seenAs});
                }
                c.args = std::move(args);
                // `take pairAt(i).1`: the part was already taken out of what it was read from, and `fin sun = skyAt(i).sun` needs no copy of it.
                if ((c.name == "__take" || c.name == "__isolated") && c.args.size() == 1 && takenOut(c.args[0])) return c.args[0];
                if (c.receiver) c.receiver = holdMade(expression(c.receiver));
                if (closure && replaceable(c.receiver)) {
                    // `late.call()`, whose body puts another closure there. An argument may do so too, before the call: that has one of its own then.
                    if (holding && !std::all_of(c.args.begin(), c.args.end(), quiet)) c.receiver = hold(isolatedPlace(c.receiver));
                    else c.keepsCallee = !settles(*closure);
                }
                if (closure) {
                    size_t original = c.args.size();
                    for (size_t i = 0; i < original; i++) {
                        if (ownershipFlag(*closure, (int32_t)i)) c.args.push_back(make(arena, IrExprBoolLiteral{givenAway(c.args[i])}));
                    }
                    if (c.args.size() != original) {
                        c.receiver = make(arena, IrExprNumCast{c.receiver, withOwnershipFlags(*closure, c.args.size() - original)});
                    }
                }
                // A moved element leaves an empty slot. The array and its
                // other elements live through the move, then go together.
                if (c.name == "__take" && c.args.size() == 1) {
                    if (const IrExprIndex* index = as<IrExprIndex>(c.args[0]); index && irIs<IrTypeArray>(typeOf(index->target)) &&
                        madeToBeRead(index->target)) {
                        c.args[0] = make(arena, IrExprIndex{hold(index->target), index->index, index->type});
                    }
                }
                // A 16-byte value handed back through an erased result (a `T` or
                // a `T?`) comes in a cell the caller now owns: it reads the value,
                // then frees the cell. A borrowed result stays the callee's.
                const IrTypeNullable* optional = callee && irIs<IrTypeNullable>(callee->returnType) ? irAs<IrTypeNullable>(c.type) : nullptr;
                bool cellResult = callee && erased(callee->returnType) && IrTypes::crossesInCell(optional ? optional->inner : c.type) &&
                                  (!callee->body.empty() || callee->isPrecompiled) && !context.returnsBorrow(c.name) &&
                                  c.name != "async";
                IrType resultType = c.type;
                IrExpr lowered = make(arena, std::move(c));
                return cellResult ? call("__cellResult", {lowered}, resultType) : lowered;
            }
            // What a constructed value or a literal holds, it owns.
            case IrExprKind::StructCtor: {
                IrExprStructCtor c = cast<IrExprStructCtor>(expr);
                bool shows = false;
                for (size_t i = 0; i < c.args.size(); i++) {
                    std::optional<std::string> field;
                    if (i < c.fieldNames.size()) {
                        field = c.fieldNames[i];
                    } else if (const IrTypeNamed* named = irAs<IrTypeNamed>(c.type)) {
                        if (const OrderedMap<std::string, IrField>* fs = context.fields.get(named->name); fs && i < fs->size()) {
                            field = fs->entries[i].first;
                        }
                    }
                    IrExpr value = expression(c.args[i]);
                    const IrVariantPayload* payload = context.payload(c, i);
                    bool owned = payload ? !payload->borrowed : field && context.ownsField(c.type, *field);
                    // `Outline(meshOf(id))`: a borrow field shows a value nothing else keeps.
                    bool lent = payload ? payload->borrowed : field && lendsField(c.type, *field);
                    IrExpr shown = lent && givenAway(value) ? hold(value) : value;
                    shows = shows || !same(shown, value);
                    c.args[i] = owned ? isolatedPlace(value) : shown;
                }
                IrExpr built = make(arena, std::move(c));
                if (shows) showing.push_back(built);
                return built;
            }
            case IrExprKind::MethodCall: {
                IrExprMethodCall c = cast<IrExprMethodCall>(expr);
                c.target = expression(c.target);
                bool storing = stores(cast<IrExprMethodCall>(expr));
                IrType targetType = typeOf(c.target);
                for (size_t i = 0; i < c.args.size(); i++) c.args[i] = copyIfKept(c.args[i], storing || !onlyLooked(targetType, c.name, i));
                for (size_t i = 0; i < c.args.size(); i++) {
                    IrExpr argument = copyCallablePlace(expression(c.args[i]));
                    if (storing) argument = isolatedPlace(argument);
                    else if (holdsText(argument)) argument = givenText(argument, targetType, c.name, (int32_t)i);
                    else if (context.memberKeepsView(targetType, c.name, (int32_t)i, argument)) argument = ownPack(argument);
                    else if (context.memberLooksAt(targetType, c.name, (int32_t)i)) argument = shownToMember(argument, irCast<IrTypeNamed>(targetType).name, c.name, (int32_t)i);
                    else if (onlyLooked(targetType, c.name, i)) argument = holdMade(argument);
                    c.args[i] = argument;
                }
                // `shapeOf(5).area()`, `idsOf(5).contains(3)`: made to be asked once.
                const IrFunction* member = context.implementer(targetType, c.name);
                bool asked = member ? member->refParams.contains(0) : irIs<IrTypeArray>(targetType) && c.name != "fill";
                if (asked) c.target = holdMade(c.target);
                return make(arena, std::move(c));
            }
            case IrExprKind::ArrayLiteral: {
                IrExprArrayLiteral c = cast<IrExprArrayLiteral>(expr);
                bool lent = irCast<IrTypeArray>(c.type).lent.has_value();
                for (IrExpr& e : c.elements) e = lent ? expression(e) : isolatedPlace(expression(e));
                return make(arena, std::move(c));
            }
            // A tuple of borrow parameters is a view of them, a part declared a borrow is seen where it is,
            // and what a call lends may be such a part; anything else a tuple holds, it owns.
            case IrExprKind::TupleLit: {
                IrExprTupleLit c = cast<IrExprTupleLit>(expr);
                const IrTypeTuple* tuple = irAs<IrTypeTuple>(c.type);
                for (size_t i = 0; i < c.elements.size(); i++) {
                    IrExpr value = expression(c.elements[i]);
                    const IrExprVar* var = as<IrExprVar>(value);
                    bool viewed = (tuple && tuple->lends(i)) || (var && borrowParameters.contains(var->name));
                    c.elements[i] = viewed ? value : isolatedPlace(value, true);
                }
                if (context.fields.tuples) {
                    for (size_t i = 0; i < c.elements.size(); i++) {
                        if (ownPart(c.elements[i])) c.own(i);
                    }
                }
                return make(arena, std::move(c));
            }
            case IrExprKind::Binary: {
                IrExprBinary c = cast<IrExprBinary>(expr);
                c.left = expression(c.left);
                c.right = expression(c.right);
                // `if world.selected() == null`: a pack made only to be looked for goes once it was.
                if (isNull(c.right) && irIs<IrTypeNullable>(typeOf(c.left)) && freshArgument(c.left)) c.left = call("__temporary", {c.left}, typeOf(c.left));
                if (isNull(c.left) && irIs<IrTypeNullable>(typeOf(c.right)) && freshArgument(c.right)) c.right = call("__temporary", {c.right}, typeOf(c.right));
                // So do two made only to be compared.
                if (irIs<IrTypeBool>(c.type)) {
                    if (!isNull(c.right)) c.left = holdMade(c.left);
                    if (!isNull(c.left)) c.right = holdMade(c.right);
                }
                return make(arena, std::move(c));
            }
            case IrExprKind::Unary: {
                IrExprUnary c = cast<IrExprUnary>(expr);
                c.operand = expression(c.operand);
                return make(arena, std::move(c));
            }
            case IrExprKind::Member: {
                IrExprMember c = cast<IrExprMember>(expr);
                c.target = expression(c.target);
                return partOf(std::move(c));
            }
            case IrExprKind::Index: {
                IrExprIndex c = cast<IrExprIndex>(expr);
                c.target = expression(c.target);
                c.index = expression(c.index);
                if (irIs<IrTypeArray>(typeOf(c.target)) && context.keepsNothing(c.type)) c.target = readOnce(c.target);
                return make(arena, std::move(c));
            }
            case IrExprKind::IfExpr: {
                IrExprIfExpr c = cast<IrExprIfExpr>(expr);
                c.condition = expression(c.condition);
                c.thenExpr = expression(c.thenExpr);
                c.elseExpr = expression(c.elseExpr);
                return make(arena, std::move(c));
            }
            case IrExprKind::CatchExpr: {
                IrExprCatchExpr c = cast<IrExprCatchExpr>(expr);
                c.expr = expression(c.expr);
                c.fallback = expression(c.fallback);
                return make(arena, std::move(c));
            }
            case IrExprKind::NumCast: {
                IrExprNumCast c = cast<IrExprNumCast>(expr);
                c.value = expression(c.value);
                return make(arena, std::move(c));
            }
            case IrExprKind::Await: {
                IrExprAwait c = cast<IrExprAwait>(expr);
                c.value = expression(c.value);
                return make(arena, std::move(c));
            }
            case IrExprKind::StringTemplate: {
                IrExprStringTemplate c = cast<IrExprStringTemplate>(expr);
                for (IrTemplatePart& p : c.parts) {
                    if (p.isLiteral) continue;
                    p.expr = expression(p.expr);
                    p.expr = holdMade(p.expr);
                }
                return make(arena, std::move(c));
            }
            case IrExprKind::VariantLit: {
                IrExprVariantLit c = cast<IrExprVariantLit>(expr);
                for (IrExpr& e : c.elements) e = expression(e);
                return make(arena, std::move(c));
            }
            case IrExprKind::SetLit: {
                IrExprSetLit c = cast<IrExprSetLit>(expr);
                for (IrExpr& e : c.elements) e = expression(e);
                return make(arena, std::move(c));
            }
            case IrExprKind::MapLit: {
                IrExprMapLit c = cast<IrExprMapLit>(expr);
                for (auto& [key, value] : c.entries) {
                    key = expression(key);
                    value = expression(value);
                }
                return make(arena, std::move(c));
            }
            case IrExprKind::TupleAccess: {
                IrExprTupleAccess c = cast<IrExprTupleAccess>(expr);
                c.target = expression(c.target);
                return partOf(std::move(c));
            }
            case IrExprKind::EnumToString: {
                IrExprEnumToString c = cast<IrExprEnumToString>(expr);
                c.value = holdMade(expression(c.value));
                return make(arena, std::move(c));
            }
            case IrExprKind::Spread: {
                IrExprSpread c = cast<IrExprSpread>(expr);
                c.array = expression(c.array);
                return make(arena, std::move(c));
            }
            case IrExprKind::Lambda: {
                IrExprLambda c = cast<IrExprLambda>(expr);
                std::vector<IrExprVar*> owners;
                if (task) {
                    for (const auto& [name, value] : c.captureInitializers) {
                        IrType t = typeOf(value);
                        if (irIs<IrTypeNamed>(t) || irIs<IrTypePointer>(t) || irIs<IrTypeNullable>(t)) owners.push_back(make(arena, IrExprVar{name, t}));
                    }
                }
                const IrTypeFunction& callable = irCast<IrTypeFunction>(c.type);
                size_t count = callable.params.size();
                // Its `Copy` packs are lent, as a named function's are: taking one takes a copy.
                OrderedSet<std::string> lent;
                // A `T!` one is the caller's own place.
                OrderedSet<std::string> borrowed;
                OrderedMap<std::string, IrType> places;
                for (size_t i = 0; i < c.params.size(); i++) {
                    const auto& [name, type] = c.params[i];
                    if (lendsPlace(callable, (int32_t)i)) {
                        borrowed.add(name);
                        places.set(name, type);
                        continue;
                    }
                    if (i >= count) continue;
                    if (isClosure(presentType(type))) owners.push_back(make(arena, IrExprVar{name, type}));
                    else if (lentByValue(type, context.copied)) lent.add(name);
                }
                Body inner(arena, context, false, lent, borrowed);
                // A captured place needs the same replacement as an exclusive
                // parameter. Reading the old pack also makes a write-only
                // capture visible to both code generators.
                for (const std::string& name : c.byRefCaptures) {
                    if (IrExprVar* local = owned(name)) places.set(name, local->type);
                    else if (const IrType* outer = callersPlaces.get(name)) places.set(name, *outer);
                }
                inner.callersPlaces = places;
                for (size_t i = 0; i < count && i < c.params.size(); i++) {
                    if (!ownershipFlag(callable, (int32_t)i)) continue;
                    const auto& [name, type] = c.params[i];
                    std::string flag = "__owner_given_" + str((int32_t)i);
                    owners.push_back(make(arena, IrExprVar{name, type}));
                    inner.conditionalOwners.set(name, make(arena, IrExprVar{flag, IrTypes::boolean()}));
                    c.params.emplace_back(flag, IrTypes::boolean());
                }
                if (!inner.conditionalOwners.empty()) c.type = withOwnershipFlags(callable, inner.conditionalOwners.size());
                c.body = inner.lower(c.body, true, false, std::nullopt, owners);
                return make(arena, std::move(c));
            }
            default:
                return expr;
        }
    }

    /** The value a `return` hands back, with each owned local it stores into a constructed value moved there. */
    IrExpr moveOwnersIntoResult(const IrExpr& value) {
        OrderedMap<std::string, int32_t> uses;
        bool opaque = false;
        std::function<void(const IrExpr&)> count = [&](const IrExpr& expr) {
            switch (expr.kind()) {
                case IrExprKind::Var: {
                    const std::string& n = cast<IrExprVar>(expr).name;
                    const int32_t* u = uses.get(n);
                    uses.set(n, (u ? *u : 0) + 1);
                    break;
                }
                case IrExprKind::StructCtor:
                    for (const IrExpr& a : cast<IrExprStructCtor>(expr).args) count(a);
                    break;
                case IrExprKind::ArrayLiteral:
                    for (const IrExpr& a : cast<IrExprArrayLiteral>(expr).elements) count(a);
                    break;
                case IrExprKind::TupleLit:
                    for (const IrExpr& a : cast<IrExprTupleLit>(expr).elements) count(a);
                    break;
                case IrExprKind::Call: {
                    const IrExprCall& c = cast<IrExprCall>(expr);
                    for (const IrExpr& a : c.args) count(a);
                    if (c.receiver) count(c.receiver);
                    break;
                }
                case IrExprKind::MethodCall: {
                    const IrExprMethodCall& c = cast<IrExprMethodCall>(expr);
                    count(c.target);
                    for (const IrExpr& a : c.args) count(a);
                    break;
                }
                case IrExprKind::Member: count(cast<IrExprMember>(expr).target); break;
                case IrExprKind::Index:
                    count(cast<IrExprIndex>(expr).target);
                    count(cast<IrExprIndex>(expr).index);
                    break;
                case IrExprKind::Binary:
                    count(cast<IrExprBinary>(expr).left);
                    count(cast<IrExprBinary>(expr).right);
                    break;
                case IrExprKind::Unary: count(cast<IrExprUnary>(expr).operand); break;
                case IrExprKind::IfExpr: {
                    const IrExprIfExpr& e = cast<IrExprIfExpr>(expr);
                    count(e.condition);
                    count(e.thenExpr);
                    count(e.elseExpr);
                    break;
                }
                case IrExprKind::NumCast: count(cast<IrExprNumCast>(expr).value); break;
                case IrExprKind::IntLiteral:
                case IrExprKind::DoubleLiteral:
                case IrExprKind::StringLiteral:
                case IrExprKind::BoolLiteral:
                case IrExprKind::CharLiteral:
                case IrExprKind::EnumLiteral:
                    break;
                default:
                    opaque = true;
                    break;
            }
        };
        count(value);
        // Something this walk cannot see inside may name the local too.
        if (opaque) return value;
        auto movable = [&](const IrExpr& argument) -> IrExprVar* {
            const IrExprVar* local = as<IrExprVar>(argument);
            if (!local) return nullptr;
            const int32_t* u = uses.get(local->name);
            if (!u || *u != 1 || context.copied(local->type) || !allocates(local->type, context.fields)) return nullptr;
            IrExprVar* o = origin(*local);
            return o && o->name == local->name ? o : nullptr;
        };
        std::function<IrExpr(const IrExpr&)> rewrite = [&](const IrExpr& expr) -> IrExpr {
            if (const IrExprTupleLit* tuple = as<IrExprTupleLit>(expr); tuple && context.fields.tuples) {
                IrExprTupleLit c = *tuple;
                for (size_t i = 0; i < c.elements.size(); i++) {
                    IrExprVar* owner = movable(c.elements[i]);
                    c.elements[i] = owner ? call("__take", {IrExpr(owner)}, owner->type) : rewrite(c.elements[i]);
                    if (owner) c.own(i);
                }
                return make(arena, std::move(c));
            }
            const IrExprStructCtor* ctor = as<IrExprStructCtor>(expr);
            if (!ctor) return expr;
            IrExprStructCtor c = *ctor;
            for (size_t i = 0; i < c.args.size(); i++) {
                IrExprVar* owner = context.ownsPart(c, i) ? movable(c.args[i]) : nullptr;
                c.args[i] = owner ? call("__take", {IrExpr(owner)}, owner->type) : rewrite(c.args[i]);
            }
            return make(arena, std::move(c));
        };
        return rewrite(value);
    }

    /** What a `return` of [value] hands the caller, who will own and free it. */
    IrExpr handedOver(const IrExpr& value) {
        if (const IrExprIfExpr* e = as<IrExprIfExpr>(value); e && !borrowedReturn) {
            IrExpr thenExpr = handedOver(e->thenExpr);
            IrExpr elseExpr = handedOver(e->elseExpr);
            if (same(thenExpr, e->thenExpr) && same(elseExpr, e->elseExpr)) return value;
            IrExprIfExpr c = *e;
            c.thenExpr = thenExpr;
            c.elseExpr = elseExpr;
            return make(arena, std::move(c));
        }
        IrExprVar* owner = nullptr;
        if (const IrExprVar* v = as<IrExprVar>(value)) owner = origin(*v);
        if (owner) return call("__take", {IrExpr(owner)}, typeOf(value));
        if (borrowedReturn) return value;
        return isolatedPlace(value);
    }

    /**
     * [value], about to be stored, as one its new place alone owns: a copy where
     * it is a `Copy` value something else goes on holding, whichever way it is
     * reached: named, lent by a call, or chosen by an `if`, a `??` or a `catch`.
     * With [viewed], what a call lends is stored as the view it is, unless it is
     * chosen beside a value made for the place.
     */
    IrExpr isolatedPlace(const IrExpr& value, bool viewed = false) {
        // A pack seen through a spec is seen through one of its own; so is one seen as an optional, or known to be there.
        if (const IrExprNumCast* view = as<IrExprNumCast>(value);
            view && (context.seenThroughView(typeOf(view->value), view->type) || irEquals(presentType(typeOf(view->value)), presentType(view->type)))) {
            IrExpr pack = isolatedPlace(view->value, viewed);
            return same(pack, view->value) ? value : make(arena, IrExprNumCast{pack, view->type});
        }
        if (const IrExprIfExpr* e = as<IrExprIfExpr>(value)) {
            viewed = viewed && someoneElses(e->thenExpr) && someoneElses(e->elseExpr);
            IrExpr thenExpr = isolatedPlace(e->thenExpr, viewed);
            IrExpr elseExpr = isolatedPlace(e->elseExpr, viewed);
            if (same(thenExpr, e->thenExpr) && same(elseExpr, e->elseExpr)) return value;
            IrExprIfExpr c = *e;
            c.thenExpr = thenExpr;
            c.elseExpr = elseExpr;
            return make(arena, std::move(c));
        }
        if (const IrExprCatchExpr* e = as<IrExprCatchExpr>(value)) {
            viewed = viewed && someoneElses(e->expr) && someoneElses(e->fallback);
            IrExpr tried = isolatedPlace(e->expr, viewed);
            IrExpr fallback = isolatedPlace(e->fallback, viewed);
            if (same(tried, e->expr) && same(fallback, e->fallback)) return value;
            IrExprCatchExpr c = *e;
            c.expr = tried;
            c.fallback = fallback;
            return make(arena, std::move(c));
        }
        if (const IrExprCall* e = coalescing(value)) {
            viewed = viewed && someoneElses(e->args[0]) && someoneElses(e->args[1]);
            IrExpr first = isolatedPlace(e->args[0], viewed);
            IrExpr second = isolatedPlace(e->args[1], viewed);
            if (same(first, e->args[0]) && same(second, e->args[1])) return value;
            return call(e->name, {first, second}, e->type);
        }
        if (isNull(value) || !context.copiedWhereStored(typeOf(value))) return value;
        return isPlace(value) || (!viewed && lentByCall(value)) ? call("__isolated", {holdMade(value)}, typeOf(value)) : value;
    }

    /**
     * [value], given to a call that keeps it or not: what the generator marked
     * as a `Copy` value of a type parameter (`__witness_copy(d, x)`) is copied
     * for one that does, and lent as it is to one that only looks.
     */
    IrExpr copyIfKept(const IrExpr& value, bool kept) {
        if (const IrExprIfExpr* e = as<IrExprIfExpr>(value)) {
            IrExprIfExpr c = *e;
            c.thenExpr = copyIfKept(e->thenExpr, kept);
            c.elseExpr = copyIfKept(e->elseExpr, kept);
            return same(c.thenExpr, e->thenExpr) && same(c.elseExpr, e->elseExpr) ? value : IrExpr(make(arena, std::move(c)));
        }
        if (const IrExprNumCast* seen = as<IrExprNumCast>(value)) {
            IrExpr held = copyIfKept(seen->value, kept);
            return same(held, seen->value) ? value : make(arena, IrExprNumCast{held, seen->type});
        }
        const IrExprCall* c = as<IrExprCall>(value);
        if (!c || c->name != WITNESS_COPY) return value;
        return kept ? call("__witness_clone", c->args, c->type) : c->args[1];
    }

    /** What a local that owns its value starts with. A place it is given as it is was moved there: nobody else frees it. */
    IrExpr ownStart(const IrExpr& initializer) { return isPlace(initializer) ? initializer : isolatedPlace(initializer); }

    /** Whether no closure a call through a function value of [type] may run changes or destroys a value with a block in it. */
    bool settles(const IrTypeFunction& type) const {
        const std::vector<std::string>& runs = context.reachedBy(type);
        return !runs.empty() && std::all_of(runs.begin(), runs.end(), [&](const std::string& name) { return context.settles(name); });
    }

    /** Whether code out of this function's sight may put another closure where [callee], one being called, is read from. */
    bool replaceable(const IrExpr& callee) {
        if (const IrExprNumCast* seen = as<IrExprNumCast>(callee)) return replaceable(seen->value);
        if (const IrExprIfExpr* e = as<IrExprIfExpr>(callee)) return replaceable(e->thenExpr) || replaceable(e->elseExpr);
        if (const IrExprCatchExpr* e = as<IrExprCatchExpr>(callee)) return replaceable(e->expr) || replaceable(e->fallback);
        if (const IrExprCall* e = coalescing(callee)) return replaceable(e->args[0]) || replaceable(e->args[1]);
        if (const IrExprVar* v = as<IrExprVar>(callee)) return context.reachable.contains(v->name) || callersPlaces.contains(v->name);
        return isPlace(callee) || lentByCall(callee);
    }

    /** Whether working out [value] runs no code of the program's: a literal, a place, or a sum of such. */
    static bool quiet(const IrExpr& value) {
        switch (value.kind()) {
            case IrExprKind::Var:
            case IrExprKind::IntLiteral:
            case IrExprKind::DoubleLiteral:
            case IrExprKind::StringLiteral:
            case IrExprKind::EnumLiteral:
            case IrExprKind::BoolLiteral:
            case IrExprKind::CharLiteral:
            case IrExprKind::UnitLiteral:
            case IrExprKind::Lambda: return true;
            case IrExprKind::Member: return quiet(cast<IrExprMember>(value).target);
            case IrExprKind::TupleAccess: return quiet(cast<IrExprTupleAccess>(value).target);
            case IrExprKind::Index: return quiet(cast<IrExprIndex>(value).target) && quiet(cast<IrExprIndex>(value).index);
            case IrExprKind::NumCast: return quiet(cast<IrExprNumCast>(value).value);
            case IrExprKind::Unary: return quiet(cast<IrExprUnary>(value).operand);
            case IrExprKind::Binary: return quiet(cast<IrExprBinary>(value).left) && quiet(cast<IrExprBinary>(value).right);
            case IrExprKind::Call: {
                const IrExprCall& c = cast<IrExprCall>(value);
                return (c.name == "__isolated" || c.name == "__take" || c.name == "__temporary") && !c.receiver && quiet(c.args[0]);
            }
            default: return false;
        }
    }

    /** Whether [value] is what a call lends: a borrow of something that goes on holding it. */
    bool lentByCall(const IrExpr& value) {
        if (const IrExprCall* c = as<IrExprCall>(value)) {
            // The program keeps the one instance `inject` answers with.
            if (c->name == "__inject") return true;
            return !c->receiver && context.functions.contains(c->name) && context.returnsBorrow(c->name);
        }
        const IrExprMethodCall* m = as<IrExprMethodCall>(value);
        const IrFunction* function = m ? context.implementer(typeOf(m->target), m->name) : nullptr;
        return function && context.returnsBorrow(function->name);
    }

    /**
     * [place], reached through what a call lends, read from a local that keeps
     * the borrow and is declared into [out]: the call is made once, however
     * often the place is looked at.
     */
    IrExpr throughLent(const IrExpr& place, std::vector<IrStmt>& out) {
        if (const IrExprMember* m = as<IrExprMember>(place)) {
            IrExpr target = throughLent(m->target, out);
            if (same(target, m->target)) return place;
            IrExprMember c = *m;
            c.target = target;
            return make(arena, std::move(c));
        }
        if (const IrExprIndex* i = as<IrExprIndex>(place)) {
            IrExpr target = throughLent(i->target, out);
            if (same(target, i->target)) return place;
            return make(arena, IrExprIndex{target, i->index, i->type});
        }
        if (!lentByCall(place)) return place;
        std::string name = "__lent_place_" + std::to_string(temporary++);
        IrType type = typeOf(place);
        out.push_back(make(arena, IrStmtFinDecl{name, type, place}));
        return make(arena, IrExprVar{name, type});
    }

    /** `all.first().item = …`, `all.first().row[i] = …`: [stmt] writing to a place its local leads to, so what the place held can go. */
    IrStmt throughLent(const IrStmt& stmt, std::vector<IrStmt>& out) {
        if (const IrStmtMemberAssign* m = as<IrStmtMemberAssign>(stmt)) {
            IrStmtMemberAssign c = *m;
            c.target = throughLent(m->target, out);
            return same(c.target, m->target) ? stmt : IrStmt(make(arena, std::move(c)));
        }
        if (const IrStmtIndexAssign* i = as<IrStmtIndexAssign>(stmt)) {
            IrStmtIndexAssign c = *i;
            c.target = throughLent(i->target, out);
            return same(c.target, i->target) ? stmt : IrStmt(make(arena, std::move(c)));
        }
        return stmt;
    }

    /** A local, a field, an element or a part of a tuple: what holds a value goes on holding it when it is read. */
    static bool isPlace(const IrExpr& value) {
        return is<IrExprVar>(value) || is<IrExprMember>(value) || is<IrExprIndex>(value) || is<IrExprTupleAccess>(value);
    }

    /**
     * Whether [value], a part of a tuple being built, is a block the tuple is
     * then the only owner of: built, returned by value, moved out of its place
     * or a copy. A place nobody took it from keeps it.
     */
    bool ownPart(const IrExpr& value) {
        IrType type = presentType(typeOf(value));
        switch (value.kind()) {
            case IrExprKind::NumCast: {
                // An erased slot holds an optional number, or a 16-byte one, in a cell made for it.
                const IrExprNumCast& seen = cast<IrExprNumCast>(value);
                if (irIs<IrTypeAny>(seen.type) && IrTypes::crossesInCell(typeOf(seen.value))) return true;
                return ownPart(seen.value);
            }
            case IrExprKind::IfExpr: return ownPart(cast<IrExprIfExpr>(value).thenExpr) && ownPart(cast<IrExprIfExpr>(value).elseExpr);
            case IrExprKind::CatchExpr: return ownPart(cast<IrExprCatchExpr>(value).expr) && ownPart(cast<IrExprCatchExpr>(value).fallback);
            case IrExprKind::StructCtor:
            case IrExprKind::ArrayLiteral:
            case IrExprKind::TupleLit:
            case IrExprKind::Lambda:
                return context.holdsBlock(type) || isClosure(type);
            case IrExprKind::Call:
            case IrExprKind::MethodCall:
                return (context.holdsBlock(type) || isClosure(type)) && !someoneElses(value);
            default: return false;
        }
    }

    /** Whether [value] is something else's: a place, or what a call lends. */
    bool someoneElses(const IrExpr& value) {
        switch (value.kind()) {
            case IrExprKind::StructCtor:
            case IrExprKind::Await:
                return false;
            case IrExprKind::NumCast: return someoneElses(cast<IrExprNumCast>(value).value);
            case IrExprKind::Call: {
                const IrExprCall& c = cast<IrExprCall>(value);
                if (coalescing(value)) return someoneElses(c.args[0]) || someoneElses(c.args[1]);
                // What a function returns is its caller's, unless it returns a borrow.
                if (c.receiver || c.name == "__take" || c.name == "__isolated") return false;
                if (!context.functions.contains(c.name)) return !context.fresh.contains(c.name);
                return context.returnsBorrow(c.name);
            }
            case IrExprKind::MethodCall: {
                const IrExprMethodCall& m = cast<IrExprMethodCall>(value);
                if (takesOut(m)) return false;
                const IrFunction* function = context.implementer(typeOf(m.target), m.name);
                return !function || context.returnsBorrow(function->name);
            }
            default:
                return true;
        }
    }

    /** [value], a pack, as one nothing else owns: a copy of a `Copy` one that is something else's. */
    IrExpr ownPack(const IrExpr& value) {
        // Each branch is a pack of its own, even where the `if` is the spec they are seen as.
        if (const IrExprIfExpr* e = as<IrExprIfExpr>(value)) {
            IrExpr thenExpr = ownPack(e->thenExpr);
            IrExpr elseExpr = ownPack(e->elseExpr);
            if (same(thenExpr, e->thenExpr) && same(elseExpr, e->elseExpr)) return value;
            IrExprIfExpr c = *e;
            c.thenExpr = thenExpr;
            c.elseExpr = elseExpr;
            return make(arena, std::move(c));
        }
        if (!context.copied(typeOf(value))) return value;
        if (const IrExprCatchExpr* e = as<IrExprCatchExpr>(value)) {
            IrExprCatchExpr c = *e;
            c.expr = ownPack(e->expr);
            c.fallback = ownPack(e->fallback);
            return make(arena, std::move(c));
        }
        if (coalescing(value)) return isolatedPlace(value);
        return someoneElses(value) ? call("__isolated", {value}, typeOf(value)) : value;
    }

    /**
     * [argument], a pack, for a by-value parameter of type [spec] that may keep
     * the view it is seen through. One only [handedBack] goes after the call
     * unless it is the result: the view, since that is what the result is.
     */
    IrExpr givenToView(const IrExpr& argument, const IrType& spec, bool handedBack) {
        IrExpr pack = ownPack(argument);
        if (!handedBack || !ownedPacks(pack, spec)) return pack;
        return call("__temporaryUnlessReturned", {make(arena, IrExprNumCast{pack, spec})}, spec);
    }

    /** Whether [value], given as [spec], is packs the call site made its own: a copy or a new one, or an `if` choosing among such. */
    bool ownedPacks(const IrExpr& value, const IrType& spec) {
        if (const IrExprIfExpr* e = as<IrExprIfExpr>(value); e && irEquals(e->type, spec)) {
            return ownedPacks(e->thenExpr, spec) && ownedPacks(e->elseExpr, spec);
        }
        return context.copied(typeOf(value)) || freshArgument(value);
    }

    /**
     * [argument], a pack or a view of one, for argument [index] of [spec]'s
     * [member], which is done with it when it returns: a copy where it may
     * change it. What nobody else has is freed after the call.
     */
    IrExpr shownToMember(const IrExpr& argument, const std::string& spec, const std::string& member, int32_t index) {
        IrExpr shown = context.views->memberChanges(spec, member, index) ? isolatedPlace(argument) : argument;
        return givenAway(shown) ? hold(shown) : holdMade(shown);
    }

    /**
     * [argument] for parameter [index] of a call through a function value of
     * type [closure]. A `Copy` pack is lent: one built or moved for the call is
     * freed after it. A closure is given as one the callee owns.
     * What a `T!` parameter is given stays the caller's place, whatever its type:
     * a value made for the call is held in one, since the closure may put another there.
     */
    IrExpr givenToClosure(const IrExpr& argument, const IrTypeFunction& closure, int32_t index) {
        if (index >= (int32_t)closure.params.size()) return argument;
        const IrType& parameter = closure.params[(size_t)index];
        // The caller owns a temporary lent to a shared callback, including
        // one compiled in a different package whose body is unavailable.
        if (closure.shared.contains(index) || lendsPlace(closure, index)) {
            bool chosen = mayMake(argument);
            return chosen || givenAway(argument) ? hold(chosen ? isolatedPlace(argument) : argument) : holdMade(argument);
        }
        // A view comes with a pack of its own, as for a named callee that may keep it.
        if (ownershipFlag(closure, index)) return context.seenThroughView(argument, parameter) ? ownPack(argument) : argument;
        if (isClosure(presentType(parameter))) return copyCallablePlace(argument);
        if (lentByValue(parameter, context.copied)) {
            return givenAway(argument) ? call("__temporary", {argument}, typeOf(argument)) : holdMade(argument);
        }
        // Any other value stays with the closure that keeps it; where none of them does, it was made for the call alone.
        if (!context.noneOf(closure, index, context.retained) && !context.noneOf(closure, index, context.kept)) return argument;
        if (holdsErased(presentType(typeOf(argument))) || !givenAway(argument)) return argument;
        return call(context.noneOf(closure, index, context.retained) ? "__temporary" : "__temporaryUnlessReturned", {argument}, typeOf(argument));
    }

    /**
     * [value], a text, for a parameter by value. Its callee is lent it, unless it
     * knows no more than that it is a type parameter's value and keeps it, or only
     * hands it back: then it comes with an owner of its own, as any such value.
     */
    IrExpr givenText(const IrExpr& value, bool keeps, bool handedBack) {
        if (const IrExprNumCast* seen = as<IrExprNumCast>(value); seen && holdsText(seen->value)) {
            return make(arena, IrExprNumCast{givenText(seen->value, keeps, handedBack), seen->type});
        }
        const IrExprCall* copy = as<IrExprCall>(value);
        const IrExpr& text = copy && copy->name == "__isolated" ? copy->args[0] : value;
        if (!keeps) return text;
        IrExpr own = call("__isolated", {text}, typeOf(text));
        return handedBack ? call("__temporaryUnlessReturned", {own}, typeOf(text)) : own;
    }

    /** The same for the argument [index] of [member], called through [type], a spec: some implementer knows it only as its type parameter's value. */
    IrExpr givenText(const IrExpr& value, const IrType& type, const std::string& member, int32_t index) {
        const IrTypeNamed* named = irAs<IrTypeNamed>(type);
        const IrSpecTable* const* spec = named ? context.specs.get(named->name) : nullptr;
        bool keeps = false;
        for (size_t i = 0; spec && i < (*spec)->impls.size(); i++) {
            const std::string* name = (*spec)->impls[i].methodFuncs.get(member);
            keeps = keeps || (name && orEmpty(context.retained, *name).contains(index + 1));
        }
        return givenText(value, keeps, false);
    }

    /** Whether [value] is a pack no place holds once it is given: built, returned new, moved out of its place, or a copy. */
    bool givenAway(const IrExpr& value) {
        if (freshArgument(value)) return true;
        const IrExprCall* c = as<IrExprCall>(value);
        return c && (c->name == "__take" || c->name == "__isolated") && context.loose(typeOf(value));
    }

    static bool isNull(const IrExpr& value) {
        const IrExprVar* v = as<IrExprVar>(value);
        return v && v->name == "__null";
    }

    bool newBranch(const IrExpr& value) {
        return (isNull(value) || !isPlace(value)) && newValue(value);
    }

    /** A value the field will be the only owner of: none, built, returned by value, moved, or a copy of a `Copy` place. */
    bool newValue(const IrExpr& value) {
        if (isNull(value) || freshArgument(value) || is<IrExprStructCtor>(value) || is<IrExprLambda>(value)) return true;
        if (const IrExprNumCast* seen = as<IrExprNumCast>(value)) return newValue(seen->value);
        // Either branch, neither of them a place: that one would have to be copied where it is read.
        if (const IrExprIfExpr* e = as<IrExprIfExpr>(value)) return newBranch(e->thenExpr) && newBranch(e->elseExpr);
        if (const IrExprCatchExpr* e = as<IrExprCatchExpr>(value)) return newBranch(e->expr) && newBranch(e->fallback);
        if (const IrExprCall* e = coalescing(value)) return newBranch(e->args[0]) && newBranch(e->args[1]);
        if ((is<IrExprCall>(value) || is<IrExprMethodCall>(value)) && !someoneElses(value)) return true;
        if (const IrExprCall* c = as<IrExprCall>(value); c && (c->name == "__take" || c->name == "__isolated")) return true;
        return isPlace(value) && context.copiedWhereStored(typeOf(value));
    }

    /**
     * A `T` that is not what the place it is stored into already holds: a
     * binding's (one owner per `T`), a call's result, or one moved out of a
     * place. A bare read of a place may be that very value.
     */
    static bool ownValue(const IrExpr& value) {
        return is<IrExprVar>(value) || is<IrExprCall>(value) || is<IrExprStructCtor>(value) || is<IrExprTupleLit>(value) || plain(typeOf(value));
    }

    /** Whether a value of [type], there or not, is a number, a truth value, a character or a vector: a slot that holds one holds it alone. */
    static bool plain(const IrType& type) {
        const IrType& held = presentType(type);
        return IrTypes::isNumeric(held) || irIs<IrTypeBool>(held) || irIs<IrTypeChar>(held) || irIs<IrTypeVector>(held);
    }

    /**
     * A generic pack's member result [expr] was thrown away, and the caller
     * owns it: it goes as the type the receiver was built at, if there is one.
     * Nothing when that is not known.
     */
    std::vector<IrStmt> releaseDiscarded(const IrExpr& expr) {
        const IrExprCall* c = as<IrExprCall>(expr);
        if (!c || c->args.empty() || !context.handed.contains(c->name)) return {};
        const IrFunction* callee = *context.functions.get(c->name);
        if (!callee->resultParam || !purePlace(c->args[0])) return {};
        const IrTypeNamed* owner = irAs<IrTypeNamed>(typeOf(c->args[0]));
        std::string drop = dropField(*callee->resultParam);
        const OrderedMap<std::string, IrField>* ownerFields = owner ? context.fields.get(owner->name) : nullptr;
        if (!ownerFields || !ownerFields->contains(drop)) return {};
        IrExpr descriptor = make(arena, IrExprMember{c->args[0], drop, IrTypes::intType()});
        return {make(arena, IrStmtExprStmt{call("__witness_drop", {descriptor, expr}, IrTypes::unit())})};
    }

    /** `__witness_drop(owner.drop, take place)`: what [place] holds goes, as the type [owner] was built at. */
    IrStmt release(const IrExpr& owner, const std::string& drop, const IrExpr& place) {
        IrExpr descriptor = make(arena, IrExprMember{owner, drop, IrTypes::intType()});
        IrExpr taken = call("__take", {place}, typeOf(place));
        return make(arena, IrStmtExprStmt{call("__witness_drop", {descriptor, taken}, IrTypes::unit())});
    }

    /** Whether a local in scope may still alias the field's current value. */
    bool aliasedPlace(const IrExpr& target, const std::string& name) {
        std::optional<std::string> place = placeKey(target);
        if (!place) return true;
        std::string key = *place + "." + name;
        for (const auto& frame : frames) {
            for (const std::string& alias : frame->memberAliases) {
                if (alias == key || startsWith(alias, key + ".")) return true;
            }
        }
        return false;
    }

    /** Whether a local in scope may alias a part of one of [array]'s elements: read from it, or from what a loop walks. */
    bool aliasedElements(const IrExpr& array) {
        std::optional<std::string> place = placeKey(array);
        if (!place) return true;
        for (const auto& frame : frames) {
            for (const std::string& alias : frame->memberAliases) {
                if (alias == *place || startsWith(alias, *place + ".") || walked.contains(alias.substr(0, alias.find('.')))) return true;
            }
        }
        return false;
    }

    /** The field a declaration's initializer reads in place: `m.items`, `m.items[i]`, `m.items[i].x`. */
    std::optional<std::string> memberPlace(const IrExpr& expr) {
        IrType type = typeOf(expr);
        // A closure read from a field is a copy.
        if (isClosure(presentType(type))) return std::nullopt;
        // A number, a flag or a text read from a field is its own value.
        if (plain(type) || (!allocates(type, context.fields) && !irIs<IrTypeNullable>(type))) return std::nullopt;
        if (const IrExprMember* m = as<IrExprMember>(expr)) {
            if (std::optional<std::string> key = placeKey(expr)) return key;
            return memberPlace(m->target);
        }
        if (const IrExprIndex* i = as<IrExprIndex>(expr)) {
            if (std::optional<std::string> place = memberPlace(i->target)) return place;
            return placeKey(i->target);
        }
        if (const IrExprTupleAccess* t = as<IrExprTupleAccess>(expr)) return memberPlace(t->target);
        return std::nullopt;
    }

    static std::optional<std::string> placeKey(const IrExpr& expr) {
        if (const IrExprVar* v = as<IrExprVar>(expr)) return v->name;
        if (const IrExprMember* m = as<IrExprMember>(expr)) {
            if (std::optional<std::string> inner = placeKey(m->target)) return *inner + "." + m->name;
        }
        return std::nullopt;
    }

    /**
     * A value moved out of its place (`take x`) into a parameter the callee
     * does not own, an erased one, one with such values in it (leftToCaller) or a
     * `Copy` pack it is lent: no owner is left behind, so the call site destroys
     * it unless the callee keeps it or hands it back.
     */
    bool movedOut(const IrExpr& value, const IrType& parameter) {
        const IrExprCall* c = as<IrExprCall>(value);
        if (!c || !parameter || !context.loose(typeOf(value))) return false;
        // Taking a lent `Copy` pack makes a copy of it, which is as loose.
        if (lentByValue(parameter, context.copied)) return c->name == "__take" || c->name == "__isolated";
        return c->name == "__take" && (erased(parameter) || leftToCaller(presentType(parameter)) || context.sees(presentType(parameter)));
    }

    /**
     * Whether a declaration's [value] is new though its source does not say so:
     * what a call through a function value made, a part taken out of a value made
     * to be read, or a choice with one of them.
     */
    bool madeLoose(const IrExpr& value) {
        if (!freshArgument(value)) return false;
        if (const IrExprNumCast* seen = as<IrExprNumCast>(value)) return madeLoose(seen->value);
        if (const IrExprIfExpr* e = as<IrExprIfExpr>(value)) return madeLoose(e->thenExpr) || madeLoose(e->elseExpr);
        if (const IrExprCatchExpr* e = as<IrExprCatchExpr>(value)) return madeLoose(e->expr) || madeLoose(e->fallback);
        if (const IrExprCall* e = coalescing(value)) return madeLoose(e->args[0]) || madeLoose(e->args[1]);
        const IrExprCall* c = as<IrExprCall>(value);
        return c && (c->receiver || takenOut(value));
    }

    /** A value nothing owns yet: constructed, or returned new by a call. */
    bool freshArgument(const IrExpr& value) {
        IrType type = typeOf(value);
        if (!context.loose(type)) return false;
        const IrExprArrayLiteral* literal = as<IrExprArrayLiteral>(value);
        if (const IrTypeArray* a = irAs<IrTypeArray>(presentType(type)); a && erased(a->element)) {
            // Its block goes; what its slots hold is the callee's. One just filled holds nothing yet.
            const IrExprCall* made = as<IrExprCall>(value);
            return literal != nullptr || (made && made->name == Intrinsics::ARRAY_FILL);
        }
        if (is<IrExprStructCtor>(value) || is<IrExprArrayLiteral>(value) || is<IrExprTupleLit>(value) || takenOut(value)) return true;
        // `Point(3)` given as a `Point?`.
        if (const IrExprNumCast* seen = as<IrExprNumCast>(value)) {
            bool whole = irEquals(presentType(typeOf(seen->value)), presentType(type)) || context.seenThroughView(typeOf(seen->value), type);
            return whole && freshArgument(seen->value);
        }
        // `load(path) catch blank()`: either is new.
        auto made = [this](const IrExpr& one) { return freshArgument(one); };
        if (const IrExprIfExpr* e = as<IrExprIfExpr>(value)) return made(e->thenExpr) && made(e->elseExpr);
        if (const IrExprCatchExpr* e = as<IrExprCatchExpr>(value)) return made(e->expr) && (made(e->fallback) || isNull(e->fallback));
        if (const IrExprCall* e = coalescing(value)) return made(e->args[0]) && made(e->args[1]);
        if (const IrExprCall* c = as<IrExprCall>(value)) return answersNew(*c);
        if (const IrExprMethodCall* m = as<IrExprMethodCall>(value)) return !someoneElses(value) && (takesOut(*m) || !erased(typeOf(value)));
        return false;
    }

    /**
     * Whether what [c], lowered, answers is a value nothing else holds: its
     * function makes each of its answers, or hands back what it was given
     * where that was made or moved for the call.
     */
    bool answersNew(const IrExprCall& c) {
        auto answers = [&](const std::string& name) {
            if (context.fresh.contains(name)) return true;
            if (!context.passing.contains(name)) return false;
            const OrderedSet<int32_t>& back = orEmpty(context.returnedOnly, name);
            return std::all_of(back.begin(), back.end(), [&](int32_t i) {
                const IrExprCall* given = i < (int32_t)c.args.size() ? as<IrExprCall>(c.args[(size_t)i]) : nullptr;
                if (given && given->name == "__temporaryUnlessReturned") return true;
                return c.receiver && (size_t)i < c.args.size() && givenAway(c.args[(size_t)i]);
            });
        };
        // `d.clone()` is a copy nobody holds yet.
        if (!c.receiver) return c.name == "__isolated" || answers(c.name);
        if (!isClosure(typeOf(c.receiver))) return false;
        // Match the source signature, before adding the ownership arguments.
        const IrExprNumCast* adapted = as<IrExprNumCast>(c.receiver);
        IrType type = adapted && isClosure(typeOf(adapted->value)) ? typeOf(adapted->value) : typeOf(c.receiver);
        const std::vector<std::string>& names = context.reachedBy(irCast<IrTypeFunction>(type));
        return !names.empty() && std::all_of(names.begin(), names.end(), answers);
    }

    /** Whether [member] of a value of [type] only looks at its argument [index]: it is lent it, whichever pack implements the spec. */
    bool onlyLooked(const IrType& type, const std::string& member, size_t index) {
        if (irIs<IrTypeArray>(type)) return member == "contains" || member == "indexOf";
        const IrFunction* function = context.implementer(type, member);
        if (!function || index + 1 >= function->params.size()) return false;
        int32_t at = (int32_t)index + 1;
        return function->refParams.contains(at) || lentByValue(function->params[(size_t)at].second, context.copied);
    }

    /**
     * Whether [value] is a choice between a value made for it and one held
     * elsewhere: whoever only looks at it is given a copy of the latter, so
     * that either can be freed afterwards.
     */
    bool mayMake(const IrExpr& value) {
        if (!context.copied(typeOf(value))) return false;
        auto made = [this](const IrExpr& one) { return freshArgument(one) || mayMake(one); };
        if (const IrExprIfExpr* e = as<IrExprIfExpr>(value)) return made(e->thenExpr) || made(e->elseExpr);
        if (const IrExprCatchExpr* e = as<IrExprCatchExpr>(value)) return made(e->expr) || made(e->fallback);
        const IrExprCall* e = coalescing(value);
        return e && (made(e->args[0]) || made(e->args[1]));
    }

    /**
     * `skyAt(hour).sun`: a part of a value made only to be read from. The value
     * goes once it was read; a part that is its own to destroy is taken out of
     * it first, and is then the reader's. One whose part can neither be left
     * behind nor taken out is held by who only looks at the part ([holdMade]).
     */
    IrExpr partOf(IrExprMember part) {
        IrType type = part.type;
        if (!madeToBeRead(part.target)) {
            // `(if near then load(id) else blank).size`: a number read out of a choice keeps nothing of it.
            if (context.keepsNothing(type)) part.target = holdMade(part.target);
            return make(arena, std::move(part));
        }
        bool taken = context.takesField(part);
        if (!taken && !context.keepsNothing(type)) return make(arena, std::move(part));
        part.target = readOnce(part.target);
        IrExpr read = make(arena, std::move(part));
        return taken ? call("__take", {read}, type) : read;
    }

    /**
     * `pairAt(i).1`: a part of a tuple made only to be read from. The tuple goes
     * once it was read; a part it owns is taken out of it first, and is then the
     * reader's. One it was lent (`(T&, Int)`) stays with whoever has it.
     */
    IrExpr partOf(IrExprTupleAccess part) {
        if (!madeToBeRead(part.target)) {
            if (context.keepsNothing(part.type)) part.target = holdMade(part.target);
            return make(arena, std::move(part));
        }
        IrType type = part.type;
        const IrExprTupleLit* written = as<IrExprTupleLit>(part.target);
        const IrTypeTuple* tuple = irAs<IrTypeTuple>(typeOf(part.target));
        bool lent = (tuple && tuple->lends((size_t)part.index)) || (written && !written->owns((size_t)part.index));
        part.target = readOnce(part.target);
        IrExpr read = make(arena, std::move(part));
        return lent || context.keepsNothing(type) ? read : call("__take", {read}, type);
    }

    /** `clock.now().second`: [value], made to be read from once, goes once it was. */
    IrExpr readOnce(const IrExpr& value) { return madeToBeRead(value) ? call("__temporary", {value}, typeOf(value)) : value; }

    /** Whether [value] is a pack, a tuple or an array nothing owns: returned new, or taken out of one that was. */
    bool madeToBeRead(const IrExpr& value) {
        const IrExprCall* c = as<IrExprCall>(value);
        bool built = is<IrExprStructCtor>(value) || (is<IrExprTupleLit>(value) && context.fields.tuples);
        if (!built && (!c || !(answersNew(*c) || takenOut(value)))) return false;
        IrType type = typeOf(value);
        if (const IrTypeArray* array = irAs<IrTypeArray>(type)) return !erased(array->element);
        const IrTypeNamed* named = irAs<IrTypeNamed>(type);
        return irIs<IrTypeTuple>(type) || (named && context.fields.contains(named->name));
    }

    /** Whether [value] is what [partOf] took out of a value made to be read. */
    static bool takenOut(const IrExpr& value) {
        const IrExprCall* c = as<IrExprCall>(value);
        if (!c || c->name != "__take" || c->args.size() != 1) return false;
        if (const IrExprIndex* index = as<IrExprIndex>(c->args[0])) {
            const IrExprCall* held = as<IrExprCall>(index->target);
            return held && held->name == "__held";
        }
        const IrExprMember* field = as<IrExprMember>(c->args[0]);
        const IrExprTupleAccess* part = as<IrExprTupleAccess>(c->args[0]);
        const IrExprCall* made = field ? as<IrExprCall>(field->target) : part ? as<IrExprCall>(part->target) : nullptr;
        return made && made->name == "__temporary";
    }

    /** Whether [owner]'s field [name] shows a value somebody else owns. What a union holds is not known, so neither is whose it is. */
    bool lendsField(const IrType& owner, const std::string& name) {
        const IrTypeNamed* named = irAs<IrTypeNamed>(owner);
        const OrderedMap<std::string, IrField>* fs = named && !context.fields.unions.contains(named->name) ? context.fields.get(named->name) : nullptr;
        const IrField* f = fs ? fs->get(name) : nullptr;
        return f && !f->ownsValue && !irIs<IrTypePointer>(f->type);
    }

    /** [value], given to a parameter that owns the closure it gets: a copy of one a place holds. */
    IrExpr copyCallablePlace(const IrExpr& value) { return isClosure(presentType(typeOf(value))) ? isolatedPlace(value) : value; }
};

/** A closure as a function of its own, and the type it was written with. */
struct Closure {
    IrFunction function;
    const IrTypeFunction* type;
};

/** The variables of [program] whose value code out of the function that reads them may change: its own, and those a closure is lent. */
OrderedSet<std::string> reachableClosures(const IrProgram& program) {
    OrderedSet<std::string> names;
    IrOptimizer walker;
    auto gather = [&](const std::vector<IrStmt>& stmts) {
        for (const IrStmt& stmt : stmts) {
            walker.forEachLambda(stmt, [&](const IrExprLambda& lambda) {
                for (const std::string& name : lambda.byRefCaptures.items) names.add(name);
            });
        }
    };
    for (const IrTopLevel& item : program.items) {
        if (const IrTopLevelFunc* f = as<IrTopLevelFunc>(item)) gather(f->function.body);
        if (const IrTopLevelTest* test = as<IrTopLevelTest>(item)) gather(test->body);
        const IrTopLevelGlobal* global = as<IrTopLevelGlobal>(item);
        if (!global) continue;
        if (const IrStmtVarDecl* v = as<IrStmtVarDecl>(global->stmt)) names.add(v->name);
    }
    return names;
}

/**
 * Every closure of [program] as a function of its own, which looks at its
 * parameters, keeps them or hands them back as one with a name does; none where
 * code out of sight may make closures too.
 */
std::deque<Closure> closuresOf(const IrProgram& program, const SpecViews& views) {
    std::deque<Closure> out;
    if (views.closuresOpen()) return out;
    IrOptimizer walker;
    auto gather = [&](const std::vector<IrStmt>& stmts) {
        for (const IrStmt& stmt : stmts) {
            walker.forEachLambda(stmt, [&](const IrExprLambda& lambda) {
                const IrTypeFunction& type = irCast<IrTypeFunction>(lambda.type);
                IrFunction function{"__closure_" + std::to_string(out.size()), lambda.params, type.ret, lambda.body};
                out.push_back({std::move(function), &type});
            });
        }
    };
    for (const IrTopLevel& item : program.items) {
        if (const IrTopLevelGlobal* global = as<IrTopLevelGlobal>(item)) gather({global->stmt});
        if (const IrTopLevelTest* test = as<IrTopLevelTest>(item)) gather(test->body);
        const IrTopLevelFunc* f = as<IrTopLevelFunc>(item);
        if (f && f->function.isPrecompiled) return {};
        if (f) gather(f->function.body);
    }
    return out;
}

}  // namespace

std::optional<size_t> storedParameter(const IrType& shape, const std::vector<std::string>& typeParams) {
    if (!shape) return std::nullopt;
    IrType held = shape;
    if (const IrTypePointer* p = irAs<IrTypePointer>(held)) held = p->inner;
    else if (const IrTypeArray* a = irAs<IrTypeArray>(held)) held = a->element;
    else if (const IrTypeNullable* o = irAs<IrTypeNullable>(held)) held = o->inner;
    const IrTypeNamed* named = irAs<IrTypeNamed>(held);
    if (!named || !named->args.empty()) return std::nullopt;
    for (size_t i = 0; i < typeParams.size(); i++) {
        if (typeParams[i] == named->name) return i;
    }
    return std::nullopt;
}

std::string dropField(const std::string& param) { return "__drop_" + param; }

IrProgram lower(Arena& arena, const IrProgram& source, SpecViews& views, const std::function<bool(const std::string&)>& returnsBorrow,
                const std::function<bool(const IrType&)>& transferredByValue, const std::function<bool(const IrType&)>& copied,
                const std::function<bool(const std::string&)>& variadic, const Facts& given,
                const std::function<void(const Facts&)>& report) {
    IrProgram program = source;
    Functions functions;
    Fields fields;
    for (const IrTopLevel& item : program.items) {
        if (const IrTopLevelStruct* s = as<IrTopLevelStruct>(item)) {
            OrderedMap<std::string, IrField> byName;
            for (const IrField& f : s->fields) byName.set(f.name, f);
            fields.set(s->name, byName);
            if (s->isUnion) fields.unions.add(s->name);
        }
    }
    OrderedSet<std::string> seenAs;
    for (const IrSpecTable& table : program.specTables) seenAs.add(table.specName);
    auto plain = [&](const IrType& type) {
        if (const IrTypeNamed* named = irAs<IrTypeNamed>(presentType(type))) {
            return !fields.contains(named->name) && !seenAs.contains(named->name) && !program.ownedSlots.contains(named->name);
        }
        return !irIs<IrTypeAny>(presentType(type)) && !irIs<IrTypeArray>(presentType(type)) && !irIs<IrTypeTuple>(presentType(type));
    };
    for (IrTopLevel& item : program.items) {
        const IrTopLevelTest* test = as<IrTopLevelTest>(item);
        if (test && !program.ownedSlots.empty()) {
            IrTopLevelTest c = *test;
            c.body = takingPayloads(arena, c.body, program.ownedSlots, plain, copied, false);
            item = make(arena, std::move(c));
        }
        const IrTopLevelFunc* f = as<IrTopLevelFunc>(item);
        if (!f) continue;
        bool lends = returnsBorrow(f->function.name);
        IrFunction function = lends ? f->function : returningTakenParts(arena, f->function, transferredByValue);
        if (!program.ownedSlots.empty()) function.body = takingPayloads(arena, function.body, program.ownedSlots, plain, copied, lends);
        item = make(arena, IrTopLevelFunc{std::move(function)});
    }
    for (const IrTopLevel& item : program.items) {
        if (const IrTopLevelFunc* f = as<IrTopLevelFunc>(item)) functions.set(f->function.name, &f->function);
    }
    fields.tuples = copied(make(arena, IrTypeTuple{{IrTypes::intType(), IrTypes::intType()}}));
    std::deque<Closure> closures = closuresOf(program, views);
    for (const Closure& closure : closures) functions.set(closure.function.name, &closure.function);
    // What a function is lent rather than given, read before anything is known to be kept.
    Context lending{functions, {}, fields, copied, {}, returnsBorrow, transferredByValue, variadic, {}};
    lending.ownedSlots = program.ownedSlots;
    for (const IrSpecTable& table : program.specTables) lending.specs.set(table.specName, &table);
    for (const IrVariantShape& shape : program.variants) lending.variants.set(shape.name, &shape);
    for (const Closure& closure : closures) lending.closures.set(closure.function.name, closure.type);
    OrderedMap<std::string, OrderedSet<std::string>> lent;
    for (const auto& [name, f] : functions) lent.set(name, borrowedCopies(*f, lending));
    IndexSets emptied;
    auto [kept, returned] = keptAndReturned(lending, given, lent, emptied);
    OrderedSet<std::string> makers = arrayMakers(program, returnsBorrow);
    OrderedSet<std::string> fresh = freshResults(lending, makers, given);
    OrderedSet<std::string> passing = freshResults(lending, fresh, given, &returned);
    // One it keeps besides handing it back is not its caller's.
    for (const auto& [name, f] : functions) {
        const OrderedSet<int32_t>& back = orEmpty(returned, name);
        if (std::any_of(back.begin(), back.end(), [&](int32_t i) { return orEmpty(kept, name).contains(i); })) passing.remove(name);
    }
    OrderedSet<std::string> handed = handedResults(functions, returned, returnsBorrow, fresh, given.handed);
    if (report) report(Facts{kept, returned, fresh, passing, handed});
    Context context{functions,      retainedParameters(functions, kept, returned),
                    fields,         copied,
                    fresh,          returnsBorrow,
                    transferredByValue, variadic,
                    returnedOnlyParameters(functions, kept, returned)};
    context.views = &views;
    context.emptied = emptied;
    context.passing = passing;
    context.closures = lending.closures;
    context.kept = kept;
    for (const IrSpecTable& table : program.specTables) context.specs.set(table.specName, &table);
    context.ownedSlots = program.ownedSlots;
    for (const IrVariantShape& shape : program.variants) {
        context.variants.set(shape.name, &shape);
        context.raisesValues = context.raisesValues || shape.error;
    }
    for (const IrTopLevel& item : program.items) {
        if (const IrTopLevelEnum* choice = as<IrTopLevelEnum>(item)) context.choices.add(choice->name);
        if (const IrTopLevelExtern* bridge = as<IrTopLevelExtern>(item)) context.bridges.set(bridge->name, bridge);
    }
    context.reachable = reachableClosures(program);
    // Without `__witness_drop` no code described a type to destroy: no drop field is positive.
    context.dropping = functions.contains("__witness_drop");
    if (context.dropping) context.handed = handed;
    for (const IrTopLevel& item : program.items) {
        const IrTopLevelStruct* s = as<IrTopLevelStruct>(item);
        if (!s || !context.dropping) continue;
        const OrderedMap<std::string, IrField>* byName = fields.get(s->name);
        for (const IrField& f : s->fields) {
            std::optional<size_t> param = storedParameter(f.ownershipType, s->typeParams);
            if (!param) continue;
            std::string drop = dropField(s->typeParams[*param]);
            if (byName && byName->contains(drop)) context.drops.getOrPut(s->name, {}).set(f.name, drop);
        }
    }
    IrProgram out = program;
    out.items.clear();
    for (const IrTopLevel& item : program.items) {
        if (const IrTopLevelFunc* f = as<IrTopLevelFunc>(item)) {
            const IrFunction& function = f->function;
            OrderedSet<std::string> borrowParameters;
            for (size_t i = 0; i < function.params.size(); i++) {
                if (function.refParams.contains((int32_t)i) || function.shownParams.contains((int32_t)i)) borrowParameters.add(function.params[i].first);
            }
            Body body(arena, context, returnsBorrow(function.name), borrowedCopies(function, context), borrowParameters);
            for (int32_t i : function.exclusiveParams) {
                if (i < (int32_t)function.params.size() && !function.isTask) {
                    body.callersPlaces.set(function.params[(size_t)i].first, function.params[(size_t)i].second);
                }
            }
            std::vector<IrExprVar*> owners;
            for (size_t i = 0; i < function.params.size(); i++) {
                const auto& [name, type] = function.params[i];
                int32_t at = (int32_t)i;
                if (function.refParams.contains(at)) continue;
                // An array carries its own element cleanup, and a spec's value says
                // which pack it is. When a callee sometimes takes one, the caller
                // cannot discharge that duty.
                const IrTypeArray* array = irAs<IrTypeArray>(type);
                bool known = (array && erased(array->element)) || context.sees(presentType(type));
                bool conditional = false;
                if (known && orEmpty(kept, function.name).contains(at) &&
                    onlyTaken(arena, function.body, name, context.retained)) {
                    bool taken = false;
                    conditional = leavesUntaken(arena, function.body, name, taken) || !taken;
                }
                if (conditional || isClosure(presentType(type)) || context.ownsParameter(function, at)) {
                    owners.push_back(make(arena, IrExprVar{name, type}));
                }
            }
            IrFunction lowered = function;
            lowered.body = body.lower(function.body, true, false, std::nullopt, owners);
            std::vector<IrStmt> released = releasedParameters(arena, function, context, kept);
            lowered.body.insert(lowered.body.begin(), released.begin(), released.end());
            out.items.push_back(make(arena, IrTopLevelFunc{std::move(lowered)}));
        } else if (const IrTopLevelTest* t = as<IrTopLevelTest>(item)) {
            IrTopLevelTest c = *t;
            Body body(arena, context);
            c.body = body.lower(t->body, true);
            out.items.push_back(make(arena, std::move(c)));
        } else {
            out.items.push_back(item);
        }
    }
    return out;
}

}  // namespace OwnershipCleanup
}  // namespace azora
