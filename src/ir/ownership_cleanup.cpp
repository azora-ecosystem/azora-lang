// Ownership cleanup: the drops the IR inserts.
//
// A by-value parameter whose type allocates takes ownership of its argument
// (OWNERSHIP_BORROWING_DIP §10): the caller gave the value away (`take`, or a
// temporary), so the callee destroys it unless it moves it on. Other by-value
// parameters - `Copy` values, erased type parameters - keep the convention
// where the call site frees a temporary the callee does not keep.
//
// A `Copy` pack given by value is lent: the callee copies what it keeps of it.
// A closure is lent one the same way. Its type does not say what its body
// keeps, so the body copies what it keeps, and a call through a function value
// frees a pack built or moved for the call afterwards.
//
// A pack given to a by-value parameter of spec type is seen through a view made
// at the call. A callee that only looks at it (SpecViews) is lent the caller's
// pack. One that may keep the view owns the pack with it, so it is given a pack
// nothing else owns: a copy of a `Copy` place, or the value moved or built there.
// A call through a function value gives one when some closure may keep the view.
#include "ir/ownership_cleanup.h"

#include "base/text.h"
#include "ir/ir_optimizer.h"
#include "ir/ir_rewriter.h"
#include "ir/mangling.h"

#include <memory>

namespace azora {
namespace OwnershipCleanup {

namespace {

/** The packs with their fields; [tuples]: the program knows `Copy`, so every tuple block has one owner. */
struct Fields : OrderedMap<std::string, OrderedMap<std::string, IrField>> {
    bool tuples = false;
};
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

/**
 * [function] taking what it returns of a tuple it was given, `return pair.1`,
 * out of that tuple. Generic code hands on a type parameter's value as it is,
 * so the caller owns the part and can free the tuple with what is left in it.
 */
IrFunction returningTakenParts(Arena& arena, const IrFunction& function) {
    OrderedSet<std::string> given;
    for (size_t i = 0; i < function.params.size(); i++) {
        const auto& [name, type] = function.params[i];
        if (erasedTuple(type) && !function.refParams.contains((int32_t)i)) given.add(name);
    }
    if (given.empty() || function.isTask) return function;
    std::function<IrExpr(const IrExpr&)> taken = [&](const IrExpr& value) -> IrExpr {
        if (const IrExprIfExpr* choice = as<IrExprIfExpr>(value)) {
            IrExprIfExpr c = *choice;
            c.thenExpr = taken(c.thenExpr);
            c.elseExpr = taken(c.elseExpr);
            return make(arena, std::move(c));
        }
        const IrExprVar* whole = wholeOf(value);
        IrType type = typeOf(value);
        if (!whole || !given.contains(whole->name) || !(erased(type) || erasedTuple(type))) return value;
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
    /** Whether the tuple a function returns only shows its part at an index, which stays someone else's. */
    std::function<bool(const std::string&, size_t)> lendsPart;
    std::function<bool(const IrType&)> transferredByValue;
    std::function<bool(const std::string&)> variadic;
    IndexSets returnedOnly;
    /** The tuple parameters each function moves a part out of (`take pair.0`), by function; none is known of one compiled before. */
    IndexSets emptied;
    /** Struct -> field -> the drop field of the type parameter the field stores (storedParameter). */
    OrderedMap<std::string, OrderedMap<std::string, std::string>> drops;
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
    /** The enums: values that own nothing. */
    OrderedSet<std::string> choices;

    /** Whether a value of [type] nobody owns is a block to free, when it is there. */
    bool loose(const IrType& type) const { return allocates(presentType(type), fields); }

    /** Whether a value of [type] is a block of its own: a pack, one seen as its spec, an array, or a variant enum's case with what it holds. */
    bool holdsBlock(const IrType& type) const {
        const IrTypeNamed* named = irAs<IrTypeNamed>(type);
        return allocates(type, fields) || (named && (ownedSlots.contains(named->name) || specs.contains(named->name)));
    }

    /** The drop field that destroys what [owner]'s field [name] holds, when generic code lets it go. */
    const std::string* dropFor(const IrType& owner, const std::string& name) const {
        const IrTypeNamed* named = irAs<IrTypeNamed>(owner);
        const OrderedMap<std::string, std::string>* byField = named ? drops.get(named->name) : nullptr;
        return byField ? byField->get(name) : nullptr;
    }

    /** Whether a value of [type], a pack, reaches a parameter of type [parameter], a spec, through a view of it. */
    bool seenThroughView(const IrType& type, const IrType& parameter) const {
        const IrTypeNamed* pack = irAs<IrTypeNamed>(type);
        const IrTypeNamed* spec = irAs<IrTypeNamed>(parameter);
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

    /**
     * Whether [member] of [spec], given a pack of [type] by value as its
     * argument [index], may keep the view it sees it through.
     */
    bool memberKeepsView(const IrType& spec, const std::string& member, int32_t index, const IrExpr& argument) const {
        // An implementer's function takes the pack before the member's own arguments.
        const IrFunction* function = implementer(spec, member);
        if (!function || function->refParams.contains(index + 1) || index + 1 >= (int32_t)function->params.size()) return false;
        return seenThroughView(argument, function->params[(size_t)index + 1].second) &&
               !views->memberLooksOnly(irCast<IrTypeNamed>(spec).name, member, index);
    }

    /** Whether [function] owns its by-value parameter [index] and destroys it. */
    bool ownsParameter(const IrFunction& function, int32_t index) const {
        if (function.refParams.contains(index) || function.shownParams.contains(index)) return false;
        if ((function.variadicParam && index == *function.variadicParam) ||
            (index == (int32_t)function.params.size() - 1 && variadic(function.name))) {
            return false;
        }
        if (index < 0 || index >= (int32_t)function.params.size()) return false;
        const IrType& type = presentType(function.params[(size_t)index].second);
        return allocates(type, fields) && transferredByValue(type) && !leftToCaller(type);
    }
};

/**
 * Functions whose erased result (a `T` or a `T?`) the caller always owns: one
 * moved out of a place, built, cloned or handed on by another such call, or
 * none - never a parameter nor a place the function still holds.
 */
OrderedSet<std::string> handedResults(const Functions& functions, const IndexSets& returned,
                                      const std::function<bool(const std::string&)>& returnsBorrow, const OrderedSet<std::string>& fresh) {
    std::vector<const IrFunction*> candidates;
    OrderedSet<std::string> handed;
    for (const auto& [name, f] : functions) {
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
 * What makes a new array without a body that says so: `.() * n`, and a bridge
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
 * caller a copy of it.
 */
OrderedSet<std::string> freshResults(const Functions& functions, const Fields& fields, const OrderedSet<std::string>& makers,
                                     const std::function<bool(const std::string&)>& returnsBorrow,
                                     const std::function<bool(const IrType&)>& copied, const Facts& given) {
    std::vector<const IrFunction*> candidates;
    for (const auto& [name, f] : functions) {
        if ((allocates(presentType(f->returnType), fields) || irIs<IrTypeTuple>(f->returnType)) && !returnsBorrow(f->name) && !given.kept.contains(f->name)) {
            candidates.push_back(f);
        }
    }
    // Optimistic: recursion is assumed fresh until a return says otherwise.
    OrderedSet<std::string> fresh = makers;
    for (const IrFunction* f : candidates) fresh.add(f->name);
    for (const std::string& name : given.fresh) {
        if (functions.contains(name)) fresh.add(name);
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (const IrFunction* function : candidates) {
            if (!fresh.contains(function->name)) continue;
            OrderedSet<std::string> owned;
            bool ok = true;
            std::function<bool(const IrExpr&)> freshValue = [&](const IrExpr& value) -> bool {
                switch (value.kind()) {
                    case IrExprKind::StructCtor:
                    case IrExprKind::ArrayLiteral:
                    case IrExprKind::TupleLit:
                        return true;
                    case IrExprKind::Call: {
                        const std::string& n = cast<IrExprCall>(value).name;
                        if (const IrExprCall* either = coalescing(value)) return freshValue(either->args[0]) && freshValue(either->args[1]);
                        return n == "__take" || n == "__isolated" || fresh.contains(n);
                    }
                    case IrExprKind::NumCast: {
                        const IrExprNumCast& seen = cast<IrExprNumCast>(value);
                        return irEquals(presentType(seen.type), presentType(typeOf(seen.value))) && freshValue(seen.value);
                    }
                    case IrExprKind::CatchExpr: return freshValue(cast<IrExprCatchExpr>(value).expr) && freshValue(cast<IrExprCatchExpr>(value).fallback);
                    case IrExprKind::Var: {
                        const IrExprVar& place = cast<IrExprVar>(value);
                        return place.name == "__null" || owned.contains(place.name) || copied(place.type);
                    }
                    case IrExprKind::Member:
                    case IrExprKind::Index:
                        return copied(typeOf(value));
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
                        case IrStmtKind::FinDecl:
                            if (cast<IrStmtFinDecl>(stmt).ownsValue) owned.add(cast<IrStmtFinDecl>(stmt).name);
                            break;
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
std::pair<IndexSets, IndexSets> keptAndReturned(const Functions& functions, const Facts& given,
                                                const OrderedMap<std::string, OrderedSet<std::string>>& lent,
                                                const std::function<bool(const IrType&)>& copied, IndexSets& emptied) {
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
            auto keep = [&](const IrExpr& value) {
                std::optional<int32_t> index = parameter(value);
                if (!index) index = wholeTuple(value);
                if (!index) return;
                if (found.add(*index)) changed = true;
            };
            // What a `return` hands back: either branch of an `if` may be it.
            std::function<void(const IrExpr&)> handBack = [&](const IrExpr& value) {
                if (const IrExprIfExpr* e = as<IrExprIfExpr>(value)) {
                    handBack(e->thenExpr);
                    handBack(e->elseExpr);
                } else if (std::optional<int32_t> index = parameter(value)) {
                    if (returnedHere.add(*index)) changed = true;
                } else if (wholeTuple(value)) {
                    keep(value);
                }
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
                        // A function value may keep whatever it is given but a `Copy` pack, which it is lent.
                        const IrTypeFunction* closure = e.receiver ? irAs<IrTypeFunction>(typeOf(e.receiver)) : nullptr;
                        for (size_t i = 0; i < e.args.size(); i++) {
                            bool lentToClosure = closure && i < closure->params.size() && lentByValue(closure->params[i], copied);
                            bool indirect = e.receiver && !lentToClosure;
                            // `alloc^ args` takes the elements out of the array, and leaves the array.
                            bool emptied = e.name == "__alloc" && irIs<IrTypeArray>(typeOf(e.args[i]));
                            // A part moved out of a tuple leaves the tuple with the caller.
                            bool part = e.name == "__take" && is<IrExprTupleAccess>(e.args[i]);
                            bool held = indirect || kept.contains((int32_t)i) || (keptByIntrinsic(e.name, i) && !emptied && !part);
                            if (held && !copiedTake(e)) keep(e.args[i]);
                            visit(e.args[i]);
                        }
                        visit(e.receiver);
                        break;
                    }
                    case IrExprKind::MethodCall: {
                        const IrExprMethodCall& e = cast<IrExprMethodCall>(expr);
                        if (stores(e)) {
                            for (const IrExpr& a : e.args) keep(a);
                        }
                        visit(e.target);
                        for (const IrExpr& a : e.args) visit(a);
                        break;
                    }
                    case IrExprKind::StructCtor:
                        for (const IrExpr& a : cast<IrExprStructCtor>(expr).args) keep(a), visit(a);
                        break;
                    case IrExprKind::ArrayLiteral:
                        for (const IrExpr& a : cast<IrExprArrayLiteral>(expr).elements) keep(a), visit(a);
                        break;
                    case IrExprKind::SetLit:
                        for (const IrExpr& a : cast<IrExprSetLit>(expr).elements) keep(a), visit(a);
                        break;
                    case IrExprKind::TupleLit:
                        for (const IrExpr& a : cast<IrExprTupleLit>(expr).elements) keep(a), visit(a);
                        break;
                    case IrExprKind::MapLit:
                        for (const auto& [k, v] : cast<IrExprMapLit>(expr).entries) {
                            keep(k);
                            keep(v);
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
                            keep(IrExpr(&var));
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
                        keep(cast<IrStmtAssignment>(stmt).value);
                        visit(cast<IrStmtAssignment>(stmt).value);
                        break;
                    case IrStmtKind::IndexAssign: {
                        const IrStmtIndexAssign& s = cast<IrStmtIndexAssign>(stmt);
                        keep(s.value);
                        visit(s.target);
                        visit(s.index);
                        visit(s.value);
                        break;
                    }
                    case IrStmtKind::MemberAssign: {
                        const IrStmtMemberAssign& s = cast<IrStmtMemberAssign>(stmt);
                        keep(s.value);
                        visit(s.target);
                        visit(s.value);
                        break;
                    }
                    case IrStmtKind::Return:
                        handBack(cast<IrStmtReturn>(stmt).value);
                        visit(cast<IrStmtReturn>(stmt).value);
                        break;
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
            // Built into a value, captured, or anything else: only where it is not named at all.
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

    Body(Arena& arena, const Context& context, bool borrowedReturn = false, OrderedSet<std::string> borrowedCopies = {},
         OrderedSet<std::string> borrowParameters = {})
        : arena(arena), context(context), borrowedReturn(borrowedReturn), borrowedCopies(std::move(borrowedCopies)),
          borrowParameters(std::move(borrowParameters)) {}

    IrExpr call(const std::string& name, std::vector<IrExpr> args, IrType type) {
        return make(arena, IrExprCall{name, std::move(args), type, {}});
    }

    IrStmt purge(const IrExpr& value) { return make(arena, IrStmtExprStmt{call("__purge", {value}, IrTypes::unit())}); }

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
        bool destroyed = context.holdsBlock(held);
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
        bool made = walk.ownsIterable;
        if (!made && !purePlace(walk.iterable)) return written;
        std::string number = std::to_string(temporary++);
        IrExpr walked = made ? IrExpr(make(arena, IrExprVar{"__owner_walk_" + number, type})) : walk.iterable;
        IrStmtForEach loop = walk;
        loop.iterable = walked;
        loop.ownsIterable = false;
        std::string index = walk.indexName.value_or("__owner_at_" + number);
        bool taken = false;
        IrRewriting::Rewriter rewriter{arena, [&](const IrExpr& e) -> IrExpr {
            const IrExprCall* c = as<IrExprCall>(e);
            const IrExprVar* place = c && c->name == "__take" && c->args.size() == 1 ? as<IrExprVar>(c->args[0]) : nullptr;
            if (!place || place->name != walk.elem || irIs<IrTypeFunction>(place->type)) return IrExpr{};
            taken = true;
            IrExpr slot = make(arena, IrExprIndex{walked, make(arena, IrExprVar{index, IrTypes::intType()}), array->element});
            return call("__take", {slot}, c->type);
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

    std::optional<std::vector<IrStmt>> lowerOpt(const std::optional<std::vector<IrStmt>>& stmts) {
        if (!stmts) return std::nullopt;
        return lower(*stmts);
    }

    std::vector<IrStmt> lower(const std::vector<IrStmt>& stmts, bool root = false, bool loop = false,
                              const std::optional<std::string>& label = std::nullopt, const std::vector<IrExprVar*>& initialOwners = {}) {
        auto frame = std::make_shared<Frame>();
        frame->owners = initialOwners;
        frame->root = root;
        frame->loop = loop;
        frame->label = label;
        for (const IrStmt& s : stmts) frame->delayed = frame->delayed || is<IrStmtDefer>(s);
        frames.push_back(frame);
        std::vector<IrStmt> result;
        for (IrExprVar* owner : initialOwners) result.push_back(make(arena, IrStmtDefer{{purge(IrExpr(owner))}}));
        for (const IrStmt& written : stmts) {
            const IrStmtForEach* walk = as<IrStmtForEach>(written);
            IrStmt stmt = expressions(walk ? ownedWalk(*walk, written) : written);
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
            auto owning = [&](const std::string& name, const IrType& type, bool ownsValue, bool lazy, bool reactive) {
                if (ownsValue && !lazy && !reactive) declaration = make(arena, IrExprVar{name, type});
            };
            if (const IrStmtVarDecl* v = as<IrStmtVarDecl>(stmt)) owning(v->name, v->type, v->ownsValue, v->lazy, (bool)v->reactiveLifetime);
            else if (const IrStmtFinDecl* f = as<IrStmtFinDecl>(stmt)) owning(f->name, f->type, f->ownsValue, f->lazy, (bool)f->reactiveLifetime);
            else if (const IrStmtLetDecl* l = as<IrStmtLetDecl>(stmt)) owning(l->name, l->type, l->ownsValue, l->lazy, (bool)l->reactiveLifetime);
            if (declaration) {
                const IrTypeFunction* fn = irAs<IrTypeFunction>(declaration->type);
                if (fn && fn->isForeign) declaration = nullptr;  // an address owns nothing
            }
            if (declaration) {
                result.push_back(stmt);
                frame->owners.push_back(declaration);
                // The registration also covers a failable call that leaves this lexical body early.
                // In a `defer` body the local goes only where its block ends.
                if (deferred == 0) result.push_back(make(arena, IrStmtDefer{{purge(IrExpr(declaration))}}));
                continue;
            }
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
                    bool replaces = field && field->ownsValue && context.holdsBlock(presentType(field->type)) &&
                                    (isNull(s.value) || context.holdsBlock(presentType(valueType))) && known && newValue(s.value);
                    // A `T` the field holds is destroyed as the type its owner was built at.
                    const std::string* drop = field && field->ownsValue ? context.dropFor(typeOf(s.target), s.name) : nullptr;
                    bool releases = !replaces && drop && irIs<IrTypeAny>(field->type) && known && ownValue(s.value);
                    if (!replaces && !releases) {
                        result.push_back(stmt);
                        break;
                    }
                    std::string number = std::to_string(temporary++);
                    IrStmtMemberAssign c = s;
                    c.value = make(arena, IrExprVar{"__member_replace_" + number, valueType});
                    result.push_back(make(arena, IrStmtFinDecl{"__member_replace_" + number, valueType, releases ? s.value : isolatedPlace(s.value)}));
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
                    std::vector<IrStmt> c = cleanup(nonRootFrames());
                    result.insert(result.end(), c.begin(), c.end());
                    result.push_back(stmt);
                    break;
                }
                case IrStmtKind::ExprStmt: {
                    const IrExprMethodCall* call = as<IrExprMethodCall>(cast<IrStmtExprStmt>(stmt).expr);
                    const IrExprMethodCall* removed = call && takesOut(*call) ? call : nullptr;
                    if (removed && destroysDiscarded(removed->type)) {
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
                    c.catchBody = lowerOpt(c.catchBody);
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
                    if (const IrTypePointer* p = irAs<IrTypePointer>(bufferType)) element = p->inner;
                    else if (const IrTypeArray* a = irAs<IrTypeArray>(bufferType)) element = a->element;
                    if (!drop || !element || !irIs<IrTypeAny>(element) || !purePlace(buffer->target) || !ownValue(s.value)) {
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
                return make(arena, std::move(c));
            }
            case IrStmtKind::FinDecl: {
                IrStmtFinDecl c = cast<IrStmtFinDecl>(stmt);
                c.initializer = expression(c.initializer);
                if (c.ownsValue) c.initializer = ownStart(c.initializer);
                return make(arena, std::move(c));
            }
            case IrStmtKind::LetDecl: {
                IrStmtLetDecl c = cast<IrStmtLetDecl>(stmt);
                c.initializer = expression(c.initializer);
                if (c.ownsValue) c.initializer = ownStart(c.initializer);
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
                for (IrWhenBranch& b : c.branches) {
                    for (IrExpr& p : b.patterns) p = expression(p);
                }
                return make(arena, std::move(c));
            }
            case IrStmtKind::MemberAssign: {
                IrStmtMemberAssign c = cast<IrStmtMemberAssign>(stmt);
                c.target = expression(c.target);
                IrExpr value = expression(c.value);
                c.value = ownsField(typeOf(c.target), c.name) ? isolatedPlace(value) : value;
                return make(arena, std::move(c));
            }
            case IrStmtKind::IndexAssign: {
                IrStmtIndexAssign c = cast<IrStmtIndexAssign>(stmt);
                c.target = expression(c.target);
                c.index = expression(c.index);
                IrExpr value = expression(c.value);
                IrType targetType = typeOf(c.target);
                c.value = irIs<IrTypeArray>(targetType) || irIs<IrTypeMap>(targetType) ? isolatedPlace(value) : value;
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
                if (made && !made->receiver && context.fresh.contains(made->name)) return expression(c->args[0]);
            }
        }
        return expressionOf(expr, task);
    }

    IrExpr expressionOf(const IrExpr& expr, bool task) {
        switch (expr.kind()) {
            case IrExprKind::Call: {
                IrExprCall c = cast<IrExprCall>(expr);
                const IrFunction* const* calleeEntry = context.functions.get(c.name);
                const IrFunction* callee = calleeEntry ? *calleeEntry : nullptr;
                // A call through a function value: the closure's own type is all it says.
                const IrTypeFunction* closure = c.receiver && isClosure(typeOf(c.receiver)) ? irAs<IrTypeFunction>(typeOf(c.receiver)) : nullptr;
                std::vector<IrExpr> args;
                for (size_t i = 0; i < c.args.size(); i++) {
                    IrExpr argument = expression(c.args[i], c.name == "async" || c.name == "__launch");
                    IrType parameter = callee && i < callee->params.size() ? callee->params[i].second : IrType{};
                    int32_t at = (int32_t)i;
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
                    if (!callee && closure) {
                        args.push_back(givenToClosure(argument, *closure, at));
                    } else if (!callee) {
                        args.push_back(argument);
                    } else if (callee->refParams.contains(at)) {
                        // A shared borrow cannot be kept, so a new allocation lent to one is freed after the call too.
                        bool shared = !callee->exclusiveParams.contains(at) && !context.returnsBorrow(c.name);
                        if (shared && parameter && irIs<IrTypeAny>(parameter) && IrTypes::crossesInCell(argumentType)) {
                            // So is the cell a 16-byte value crosses an erased borrow in.
                            args.push_back(call("__temporary", {make(arena, IrExprNumCast{argument, parameter})}, parameter));
                        } else if (shared && mayMake(argument)) {
                            args.push_back(call("__temporary", {isolatedPlace(argument)}, argumentType));
                        } else if (shared && freshArgument(argument)) {
                            args.push_back(call("__temporary", {argument}, argumentType));
                        } else {
                            args.push_back(argument);
                        }
                    } else if (parameter && isClosure(parameter)) {
                        args.push_back(copyCallablePlace(argument));
                    } else if (parameter && crossesInCell(argumentType, parameter) && c.name != "async" && c.name != "__launch") {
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
                    } else if (context.ownsParameter(*callee, at)) {
                        // The callee owns what it was given and destroys it.
                        args.push_back(argument);
                    } else if (parameter && lentByValue(parameter, context.copied) && mayMake(argument)) {
                        args.push_back(call("__temporary", {isolatedPlace(argument)}, argumentType));
                    } else if (orEmpty(context.returnedOnly, c.name).contains(at) && c.name != "async" && c.name != "__launch" &&
                               (freshArgument(argument) || movedOut(argument, parameter))) {
                        args.push_back(call("__temporaryUnlessReturned", {argument}, argumentType));
                    } else if (parameter && (erased(parameter) || erasedTuple(parameter)) && orEmpty(context.retained, c.name).contains(at)) {
                        IrExpr given = isolatedPlace(argument);
                        // One only handed back goes after the call unless it is the result.
                        bool handedBack = erasedTuple(parameter) && !same(given, argument) && orEmpty(context.returnedOnly, c.name).contains(at);
                        args.push_back(handedBack ? call("__temporaryUnlessReturned", {given}, argumentType) : given);
                    } else if (parameter && erasedTuple(parameter) && context.copied(argumentType) && !freshArgument(argument) &&
                               (callee->body.empty() || orEmpty(context.emptied, c.name).contains(at))) {
                        // Generic code may move the parts out of the tuple it is given: it is given one of its own.
                        args.push_back(call("__temporary", {isolatedPlace(argument)}, argumentType));
                    } else if (!orEmpty(context.retained, c.name).contains(at) && c.name != "async" && c.name != "__launch" &&
                               (freshArgument(argument) || movedOut(argument, parameter))) {
                        args.push_back(call("__temporary", {argument}, argumentType));
                    } else {
                        args.push_back(argument);
                    }
                    if (seenAs && !irEquals(typeOf(args.back()), seenAs)) args.back() = make(arena, IrExprNumCast{args.back(), seenAs});
                }
                c.args = std::move(args);
                // `take pairAt(i).1`: the part was already taken out of what it was read from.
                if (c.name == "__take" && c.args.size() == 1 && takenOut(c.args[0])) return c.args[0];
                if (c.receiver) c.receiver = expression(c.receiver);
                // A 16-byte value handed back through an erased result (a `T` or
                // a `T?`) comes in a cell the caller now owns: it reads the value,
                // then frees the cell. A borrowed result stays the callee's.
                const IrTypeNullable* optional = callee && irIs<IrTypeNullable>(callee->returnType) ? irAs<IrTypeNullable>(c.type) : nullptr;
                bool cellResult = callee && erased(callee->returnType) && IrTypes::crossesInCell(optional ? optional->inner : c.type) &&
                                  (!callee->body.empty() || callee->isPrecompiled) && !context.returnsBorrow(c.name) &&
                                  c.name != "async" && c.name != "__launch";
                IrType resultType = c.type;
                IrExpr lowered = make(arena, std::move(c));
                return cellResult ? call("__cellResult", {lowered}, resultType) : lowered;
            }
            // What a constructed value or a literal holds, it owns.
            case IrExprKind::StructCtor: {
                IrExprStructCtor c = cast<IrExprStructCtor>(expr);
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
                    c.args[i] = field && ownsField(c.type, *field) ? isolatedPlace(value) : value;
                }
                return make(arena, std::move(c));
            }
            case IrExprKind::MethodCall: {
                IrExprMethodCall c = cast<IrExprMethodCall>(expr);
                c.target = expression(c.target);
                bool storing = stores(cast<IrExprMethodCall>(expr));
                for (size_t i = 0; i < c.args.size(); i++) {
                    IrExpr argument = copyCallablePlace(expression(c.args[i]));
                    if (storing) argument = isolatedPlace(argument);
                    else if (context.memberKeepsView(typeOf(c.target), c.name, (int32_t)i, argument)) argument = ownPack(argument);
                    c.args[i] = argument;
                }
                return make(arena, std::move(c));
            }
            case IrExprKind::ArrayLiteral: {
                IrExprArrayLiteral c = cast<IrExprArrayLiteral>(expr);
                for (IrExpr& e : c.elements) e = isolatedPlace(expression(e));
                return make(arena, std::move(c));
            }
            // A tuple of borrow parameters is a view of them, and a part a call lends may be declared
            // one (`Tuple<Id, Box!>`); anything else a tuple holds, it owns.
            case IrExprKind::TupleLit: {
                IrExprTupleLit c = cast<IrExprTupleLit>(expr);
                for (IrExpr& e : c.elements) {
                    IrExpr value = expression(e);
                    const IrExprVar* var = as<IrExprVar>(value);
                    e = var && borrowParameters.contains(var->name) ? value : isolatedPlace(value, true);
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
                if (irIs<IrTypeArray>(typeOf(c.target)) && keepsNothing(c.type)) c.target = readOnce(c.target);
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
                    if (!p.isLiteral) p.expr = expression(p.expr);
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
                c.value = expression(c.value);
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
                size_t count = irCast<IrTypeFunction>(c.type).params.size();
                // Its `Copy` packs are lent, as a named function's are: taking one takes a copy.
                OrderedSet<std::string> lent;
                for (size_t i = 0; i < c.params.size() && i < count; i++) {
                    const auto& [name, type] = c.params[i];
                    if (isClosure(type)) owners.push_back(make(arena, IrExprVar{name, type}));
                    else if (lentByValue(type, context.copied)) lent.add(name);
                }
                Body inner(arena, context, false, lent);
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
                IrExprVar* owner = i < c.fieldNames.size() && ownsField(c.type, c.fieldNames[i]) ? movable(c.args[i]) : nullptr;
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
        if (isNull(value) || !context.copied(typeOf(value))) return value;
        return isPlace(value) || (!viewed && lentByCall(value)) ? call("__isolated", {value}, typeOf(value)) : value;
    }

    /** What a local that owns its value starts with. A place it is given as it is was moved there: nobody else frees it. */
    IrExpr ownStart(const IrExpr& initializer) { return isPlace(initializer) ? initializer : isolatedPlace(initializer); }

    /** Whether [value] is what a call lends: a borrow of something that goes on holding it. */
    bool lentByCall(const IrExpr& value) {
        if (const IrExprCall* c = as<IrExprCall>(value)) return !c->receiver && context.functions.contains(c->name) && context.returnsBorrow(c->name);
        const IrExprMethodCall* m = as<IrExprMethodCall>(value);
        const IrFunction* function = m ? context.implementer(typeOf(m->target), m->name) : nullptr;
        return function && context.returnsBorrow(function->name);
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
     * [argument] for parameter [index] of a call through a function value of
     * type [closure]. A `Copy` pack is lent, and so is a view no closure keeps
     * at that position: a pack built or moved for the call is freed after it.
     * A view some closure may keep there comes with a pack of its own, as for a
     * named callee that keeps it, and a closure is given as one the callee owns.
     */
    IrExpr givenToClosure(const IrExpr& argument, const IrTypeFunction& closure, int32_t index) {
        if (index >= (int32_t)closure.params.size()) return argument;
        const IrType& parameter = closure.params[(size_t)index];
        if (isClosure(parameter)) return copyCallablePlace(argument);
        bool viewed = context.seenThroughView(argument, parameter);
        if (lentByValue(parameter, context.copied) || (viewed && context.views->closuresLookOnly(index))) {
            return givenAway(argument) ? call("__temporary", {argument}, typeOf(argument)) : argument;
        }
        return viewed ? ownPack(argument) : argument;
    }

    /** Whether [value] is a pack no place holds once it is given: built, returned new, moved out of its place, or a copy. */
    bool givenAway(const IrExpr& value) {
        if (freshArgument(value)) return true;
        const IrExprCall* c = as<IrExprCall>(value);
        return c && (c->name == "__take" || c->name == "__isolated") && context.loose(typeOf(value));
    }

    /** A receiver that names storage - a local, or a field of one. */
    static bool purePlace(const IrExpr& expr) {
        if (is<IrExprVar>(expr)) return true;
        if (const IrExprMember* m = as<IrExprMember>(expr)) return purePlace(m->target);
        return false;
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
        if (isNull(value) || freshArgument(value) || is<IrExprStructCtor>(value)) return true;
        if (const IrExprNumCast* seen = as<IrExprNumCast>(value)) return newValue(seen->value);
        // Either branch, neither of them a place: that one would have to be copied where it is read.
        if (const IrExprIfExpr* e = as<IrExprIfExpr>(value)) return newBranch(e->thenExpr) && newBranch(e->elseExpr);
        if (const IrExprCatchExpr* e = as<IrExprCatchExpr>(value)) return newBranch(e->expr) && newBranch(e->fallback);
        if (const IrExprCall* e = coalescing(value)) return newBranch(e->args[0]) && newBranch(e->args[1]);
        if ((is<IrExprCall>(value) || is<IrExprMethodCall>(value)) && !someoneElses(value)) return true;
        if (const IrExprCall* c = as<IrExprCall>(value); c && (c->name == "__take" || c->name == "__isolated")) return true;
        return isPlace(value) && context.copied(typeOf(value));
    }

    /**
     * A `T` that is not what the place it is stored into already holds: a
     * binding's (one owner per `T`), a call's result, or one moved out of a
     * place. A bare read of a place may be that very value.
     */
    static bool ownValue(const IrExpr& value) {
        return is<IrExprVar>(value) || is<IrExprCall>(value) || is<IrExprStructCtor>(value) || is<IrExprTupleLit>(value);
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
        // A number, a flag or a text read from a field is its own value.
        if (!allocates(type, context.fields) && !irIs<IrTypeNullable>(type)) return std::nullopt;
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
        return c->name == "__take" && (erased(parameter) || leftToCaller(presentType(parameter)));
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
        if (const IrExprNumCast* seen = as<IrExprNumCast>(value)) return irEquals(presentType(typeOf(seen->value)), presentType(type)) && freshArgument(seen->value);
        if (const IrExprCall* c = as<IrExprCall>(value)) return context.fresh.contains(c->name);
        return false;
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
     * it first, and is then the reader's. A value whose part can neither be
     * left behind nor taken out stays allocated.
     */
    IrExpr partOf(IrExprMember part) {
        if (!madeToBeRead(part.target)) return make(arena, std::move(part));
        IrType owner = typeOf(part.target);
        IrType type = part.type;
        bool taken = allocates(type, context.fields) && ownsField(owner, part.name);
        if (taken ? destroyedByHand(owner) : !keepsNothing(type)) return make(arena, std::move(part));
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
        if (!madeToBeRead(part.target)) return make(arena, std::move(part));
        IrType type = part.type;
        const IrExprCall* made = as<IrExprCall>(part.target);
        const IrExprTupleLit* written = as<IrExprTupleLit>(part.target);
        bool lent = (made && context.lendsPart(made->name, (size_t)part.index)) || (written && !written->owns((size_t)part.index));
        part.target = readOnce(part.target);
        IrExpr read = make(arena, std::move(part));
        return lent || keepsNothing(type) ? read : call("__take", {read}, type);
    }

    /** `clock.now().second`: [value], made to be read from once, goes once it was. */
    IrExpr readOnce(const IrExpr& value) { return madeToBeRead(value) ? call("__temporary", {value}, typeOf(value)) : value; }

    /** Whether [value] is a pack, a tuple or an array nothing owns: returned new, or taken out of one that was. */
    bool madeToBeRead(const IrExpr& value) {
        const IrExprCall* c = as<IrExprCall>(value);
        bool built = is<IrExprStructCtor>(value) || (is<IrExprTupleLit>(value) && context.fields.tuples);
        if (!built && (!c || c->receiver || !(context.fresh.contains(c->name) || takenOut(value)))) return false;
        IrType type = typeOf(value);
        if (const IrTypeArray* array = irAs<IrTypeArray>(type)) return !erased(array->element);
        const IrTypeNamed* named = irAs<IrTypeNamed>(type);
        return irIs<IrTypeTuple>(type) || (named && context.fields.contains(named->name));
    }

    /** Whether [value] is what [partOf] took out of a value made to be read. */
    static bool takenOut(const IrExpr& value) {
        const IrExprCall* c = as<IrExprCall>(value);
        if (!c || c->name != "__take" || c->args.size() != 1) return false;
        const IrExprMember* field = as<IrExprMember>(c->args[0]);
        const IrExprTupleAccess* part = as<IrExprTupleAccess>(c->args[0]);
        const IrExprCall* made = field ? as<IrExprCall>(field->target) : part ? as<IrExprCall>(part->target) : nullptr;
        return made && made->name == "__temporary";
    }

    /** Whether a value of [type] stays when the one it was read from goes: a number, a text, a plain choice. */
    bool keepsNothing(const IrType& type) const {
        if (const IrTypeNamed* n = irAs<IrTypeNamed>(type)) {
            return !context.fields.contains(n->name) && !context.specs.contains(n->name) && !context.ownedSlots.contains(n->name);
        }
        return irIs<IrTypeString>(type) || irIs<IrTypeInteger>(type) || irIs<IrTypeBool>(type) || irIs<IrTypeChar>(type) ||
               irIs<IrTypeISize>(type) || irIs<IrTypeUSize>(type) || irIs<IrTypeHalf>(type) || irIs<IrTypeFloat>(type) ||
               irIs<IrTypeDouble>(type) || irIs<IrTypeQuad>(type) || irIs<IrTypeVector>(type);
    }

    /** Whether the program says how a value of [type] is destroyed: it is then whole when it goes. */
    bool destroyedByHand(const IrType& type) const {
        const IrTypeNamed* named = irAs<IrTypeNamed>(type);
        return named && context.functions.contains(named->name + "_dtor");
    }

    bool ownsField(const IrType& owner, const std::string& name) {
        const IrTypeNamed* named = irAs<IrTypeNamed>(owner);
        if (!named) return false;
        const OrderedMap<std::string, IrField>* fs = context.fields.get(named->name);
        if (!fs) return false;
        const IrField* f = fs->get(name);
        return f && f->ownsValue;
    }

    IrExpr copyCallablePlace(const IrExpr& value) {
        if (isClosure(typeOf(value)) && isPlace(value)) {
            return call("__isolated", {value}, typeOf(value));
        }
        return value;
    }
};

}  // namespace

std::optional<size_t> storedParameter(const IrType& shape, const std::vector<std::string>& typeParams) {
    if (!shape) return std::nullopt;
    IrType held = shape;
    if (const IrTypePointer* p = irAs<IrTypePointer>(held)) held = p->inner;
    else if (const IrTypeArray* a = irAs<IrTypeArray>(held)) held = a->element;
    const IrTypeNamed* named = irAs<IrTypeNamed>(held);
    if (!named || !named->args.empty()) return std::nullopt;
    for (size_t i = 0; i < typeParams.size(); i++) {
        if (typeParams[i] == named->name) return i;
    }
    return std::nullopt;
}

std::string dropField(const std::string& param) { return "__drop_" + param; }

IrProgram lower(Arena& arena, const IrProgram& source, SpecViews& views, const std::function<bool(const std::string&)>& returnsBorrow,
                const std::function<bool(const std::string&, size_t)>& lendsPart,
                const std::function<bool(const IrType&)>& transferredByValue, const std::function<bool(const IrType&)>& copied,
                const std::function<bool(const std::string&)>& variadic, const Facts& given,
                const std::function<void(const Facts&)>& report) {
    IrProgram program = source;
    for (IrTopLevel& item : program.items) {
        const IrTopLevelFunc* f = as<IrTopLevelFunc>(item);
        if (f && !returnsBorrow(f->function.name)) item = make(arena, IrTopLevelFunc{returningTakenParts(arena, f->function)});
    }
    Functions functions;
    Fields fields;
    for (const IrTopLevel& item : program.items) {
        if (const IrTopLevelFunc* f = as<IrTopLevelFunc>(item)) functions.set(f->function.name, &f->function);
    }
    for (const IrTopLevel& item : program.items) {
        if (const IrTopLevelStruct* s = as<IrTopLevelStruct>(item)) {
            OrderedMap<std::string, IrField> byName;
            for (const IrField& f : s->fields) byName.set(f.name, f);
            fields.set(s->name, byName);
        }
    }
    fields.tuples = copied(make(arena, IrTypeTuple{{IrTypes::intType(), IrTypes::intType()}}));
    // What a function is lent rather than given, read before anything is known to be kept.
    Context lending{functions, {}, fields, copied, {}, returnsBorrow, lendsPart, transferredByValue, variadic, {}};
    OrderedMap<std::string, OrderedSet<std::string>> lent;
    for (const auto& [name, f] : functions) lent.set(name, borrowedCopies(*f, lending));
    IndexSets emptied;
    auto [kept, returned] = keptAndReturned(functions, given, lent, copied, emptied);
    OrderedSet<std::string> fresh = freshResults(functions, fields, arrayMakers(program, returnsBorrow), returnsBorrow, copied, given);
    if (report) report(Facts{kept, returned, fresh});
    Context context{functions,      retainedParameters(functions, kept, returned),
                    fields,         copied,
                    fresh,          returnsBorrow,
                    lendsPart,      transferredByValue,
                    variadic,
                    returnedOnlyParameters(functions, kept, returned)};
    context.views = &views;
    context.emptied = emptied;
    for (const IrSpecTable& table : program.specTables) context.specs.set(table.specName, &table);
    context.ownedSlots = program.ownedSlots;
    for (const IrTopLevel& item : program.items) {
        if (const IrTopLevelEnum* choice = as<IrTopLevelEnum>(item)) context.choices.add(choice->name);
    }
    // Without `__witness_drop` no code described a type to destroy: no drop field is positive.
    context.dropping = functions.contains("__witness_drop");
    if (context.dropping) context.handed = handedResults(functions, returned, returnsBorrow, fresh);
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
                if ((isClosure(type) || context.ownsParameter(function, (int32_t)i)) && !function.refParams.contains((int32_t)i)) {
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
