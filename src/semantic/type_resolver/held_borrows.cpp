// TypeResolver: the borrows bindings hold, and what ends them.
//
// `let p = xs[0].!` is good for as long as the element stays where it is. Adding to `xs` may move it, removing from `xs` or
// putting something else in its place frees it, and a call that is given `xs` to change may do either. A binding whose
// borrow has ended so is not read again: the borrow is taken anew, or what it named was cloned. What ends on one of several
// ways through the code has ended behind them, and what ends in a loop has ended on its next turn.
#include "semantic/type_resolver.h"

#include "base/collections.h"
#include "base/text.h"
#include "frontend/ast_util.h"

#include <algorithm>
#include <utility>

namespace azora {

namespace {

bool isElement(const std::string& step) { return startsWith(step, "["); }

/** Whether two steps may lead to one place: only two literal indices, or two fields, are known apart. */
bool mayMeet(const std::string& a, const std::string& b) { return a == b || (isElement(a) && isElement(b) && (a == "[]" || b == "[]")); }

bool isArray(const IrType& type) {
    if (const IrTypeNullable* optional = irAs<IrTypeNullable>(type)) return isArray(optional->inner);
    return irIs<IrTypeArray>(type);
}

/** What [argument] borrows, with a written `.&` or `.!` taken off. */
Expr borrowedPlace(const Expr& argument) {
    const ExprIsolated* written = as<ExprIsolated>(argument);
    return written ? written->value : argument;
}

template <class T>
void appendAll(std::vector<T>& into, const std::vector<T>& more) {
    into.insert(into.end(), more.begin(), more.end());
}

}  // namespace

bool TypeResolver::stepInto(HeldPlace& place, const std::string& step) {
    if (!place.through.empty()) {
        if (place.through.front() != step) return false;
        place.through.erase(place.through.begin());
        return true;
    }
    // Past what a call lends there is nothing more to tell.
    if (!place.inside) place.steps.push_back(step);
    return true;
}

const TypeRefReference* TypeResolver::lentOrNone(const TypeRef& type) { return IrTypes::borrowOf(type); }

const VariableSymbol* TypeResolver::ownerOf(const VariableSymbol* symbol) {
    for (auto found = held.capturedFrom.find(symbol); found != held.capturedFrom.end(); found = held.capturedFrom.find(symbol)) symbol = found->second;
    return symbol;
}

std::vector<TypeResolver::HeldPlace> TypeResolver::placesOf(const Expr& value) {
    auto within = [&](const Expr& target, const std::string& step, bool lent) {
        std::vector<HeldPlace> places;
        for (HeldPlace& place : placesOf(target)) {
            if (!stepInto(place, step)) continue;
            place.inside = place.inside || lent;
            places.push_back(std::move(place));
        }
        return places;
    };
    auto all = [&](const Expr& a, const Expr& b) {
        std::vector<HeldPlace> places = placesOf(a);
        appendAll(places, placesOf(b));
        return places;
    };
    switch (value.kind()) {
        case ExprKind::Identifier: {
            const VariableSymbol* symbol = ownerOf(table.lookupVariable(cast<ExprIdentifier>(value).name));
            if (!symbol) return {};
            std::vector<HeldPlace> places{HeldPlace{symbol, {}, false}};
            if (const HeldBorrow* known = held.borrows.get(symbol)) appendAll(places, known->places);
            return places;
        }
        case ExprKind::Member: {
            const ExprMember& member = cast<ExprMember>(value);
            if (isComputedMember(member)) return {};
            return within(member.target, "." + member.name, false);
        }
        case ExprKind::SafeMember: return within(cast<ExprSafeMember>(value).target, "." + cast<ExprSafeMember>(value).name, false);
        case ExprKind::TupleAccess: return within(cast<ExprTupleAccess>(value).target, "." + str(cast<ExprTupleAccess>(value).index), false);
        case ExprKind::Index: {
            const ExprIndex& index = cast<ExprIndex>(value);
            const ExprIntLiteral* literal = as<ExprIntLiteral>(index.index);
            // The `oper[]` of a pack lends something from inside it.
            bool lent = irIs<IrTypeNamed>(storedPlaceType(index.target));
            return within(index.target, literal ? "[" + str(literal->value) + "]" : "[]", lent);
        }
        case ExprKind::Grouping: return placesOf(cast<ExprGrouping>(value).expr);
        case ExprKind::NamedArg: return placesOf(cast<ExprNamedArg>(value).value);
        case ExprKind::Isolated: return placesOf(cast<ExprIsolated>(value).value);
        case ExprKind::TryPropagate: return placesOf(cast<ExprTryPropagate>(value).expr);
        case ExprKind::IfExpr: return all(cast<ExprIfExpr>(value).thenExpr, cast<ExprIfExpr>(value).elseExpr);
        case ExprKind::NullCoalesce: return all(cast<ExprNullCoalesce>(value).left, cast<ExprNullCoalesce>(value).right);
        case ExprKind::CatchExpr: return all(cast<ExprCatchExpr>(value).expr, cast<ExprCatchExpr>(value).fallback);
        case ExprKind::Cast: return placesOf(cast<ExprCast>(value).expr);
        case ExprKind::Call:
        case ExprKind::MethodCall: {
            // What a call lends lies somewhere in what it borrows from.
            std::vector<HeldPlace> places;
            auto found = lenders.find(nodeId(value));
            if (found == lenders.end()) return places;
            for (const Expr& origin : found->second) appendAll(places, placesOf(origin));
            for (HeldPlace& place : places) {
                place.inside = true;
                place.through.clear();
            }
            return places;
        }
        default: return {};
    }
}

// A temporary can be kept alive for a local view, but a result or a
// collection cannot borrow it after the statement or block that owns it.
bool TypeResolver::borrowsTemporary(const Expr& value, bool borrowed) {
    if (!value) return false;
    if (const ExprGrouping* g = as<ExprGrouping>(value)) return borrowsTemporary(g->expr, borrowed);
    if (const ExprNamedArg* a = as<ExprNamedArg>(value)) return borrowsTemporary(a->value, borrowed);
    if (const ExprIsolated* i = as<ExprIsolated>(value)) return borrowsTemporary(i->value, borrowed || isBorrow(i->op));
    if (const ExprIfExpr* choice = as<ExprIfExpr>(value)) {
        return borrowsTemporary(choice->thenExpr, borrowed) || borrowsTemporary(choice->elseExpr, borrowed);
    }
    if (const ExprIdentifier* id = as<ExprIdentifier>(value)) return temporaryViews.contains(table.lookupVariable(id->name));
    if (auto fields = borrowingFields.find(nodeId(value)); fields != borrowingFields.end()) {
        for (const auto& entry : fields->second) {
            if (borrowsTemporary(entry.second, true)) return true;
        }
    }
    if (!borrowed) return false;
    if (auto from = lenders.find(nodeId(value)); from != lenders.end()) {
        for (const Expr& origin : from->second) {
            if (borrowsTemporary(origin, true)) return true;
        }
        return false;
    }
    // A part that is itself a borrow is not the temporary's own.
    if (const ExprMember* member = as<ExprMember>(value)) return isLentPart(value) ? holdsTemporary(member->target) : borrowsTemporary(member->target, true);
    if (const ExprIndex* index = as<ExprIndex>(value)) return borrowsTemporary(index->target, true);
    return is<ExprCall>(value) || is<ExprMethodCall>(value) || is<ExprArrayLiteral>(value) ||
           (is<ExprInferredMember>(value) && cast<ExprInferredMember>(value).ctorArgs.has_value());
}

/** Whether a borrow [value] holds may show a temporary, whoever owns [value] itself. */
bool TypeResolver::holdsTemporary(const Expr& value) {
    if (!value) return false;
    if (const ExprGrouping* g = as<ExprGrouping>(value)) return holdsTemporary(g->expr);
    if (const ExprNamedArg* a = as<ExprNamedArg>(value)) return holdsTemporary(a->value);
    if (const ExprIsolated* i = as<ExprIsolated>(value)) return holdsTemporary(i->value);
    if (const ExprMember* member = as<ExprMember>(value)) return holdsTemporary(member->target);
    if (const ExprTupleAccess* part = as<ExprTupleAccess>(value)) return holdsTemporary(part->target);
    if (const ExprIndex* index = as<ExprIndex>(value)) return holdsTemporary(index->target);
    if (borrowsTemporary(value, false)) return true;
    auto any = [&](const std::vector<Expr>& values) {
        return std::any_of(values.begin(), values.end(), [&](const Expr& each) { return holdsTemporary(each); });
    };
    if (auto given = givenTo.find(nodeId(value)); given != givenTo.end()) {
        return std::any_of(given->second.begin(), given->second.end(),
                           [&](const auto& argument) { return borrowsTemporary(argument.first, argument.second) || holdsTemporary(argument.first); });
    }
    if (auto from = lenders.find(nodeId(value)); from != lenders.end()) {
        return any(from->second) || std::any_of(from->second.begin(), from->second.end(), [&](const Expr& each) { return borrowsTemporary(each, true); });
    }
    if (const ExprIfExpr* choice = as<ExprIfExpr>(value)) return holdsTemporary(choice->thenExpr) || holdsTemporary(choice->elseExpr);
    if (const ExprArrayLiteral* array = as<ExprArrayLiteral>(value)) return any(array->elements);
    if (const ExprInferredMember* built = as<ExprInferredMember>(value)) return built->ctorArgs && any(*built->ctorArgs);
    // Nothing is known of what a closure hands back, nor of what one shows.
    if (const ExprCall* call = as<ExprCall>(value)) {
        if (table.lookupStruct(call->callee)) return any(call->args);
        return !table.lookupFunction(call->callee);
    }
    return is<ExprMethodCall>(value) || is<ExprLambda>(value);
}

/** Whether [value] reads a part - of a tuple, or a field - that is declared a borrow. */
bool TypeResolver::isLentPart(const Expr& value) {
    if (lentIfThere(value)) return true;
    const ExprMember* member = as<ExprMember>(value);
    const StructType* owner = member ? packAt(member->target) : nullptr;
    const StructField* field = owner ? owner->field(member->name) : nullptr;
    return field && lentOrNone(field->typeRef);
}

/** The pack [value] is, as far as declarations tell. */
const StructType* TypeResolver::packAt(const Expr& value) {
    if (const ExprGrouping* grouping = as<ExprGrouping>(value)) return packAt(grouping->expr);
    if (const ExprMember* member = as<ExprMember>(value)) {
        const StructType* owner = packAt(member->target);
        const StructField* field = owner ? owner->field(member->name) : nullptr;
        const IrTypeNamed* named = field ? irAs<IrTypeNamed>(field->type) : nullptr;
        return named ? table.lookupStruct(named->name) : nullptr;
    }
    if (const IrTypeNamed* place = irAs<IrTypeNamed>(storedPlaceType(value))) return table.lookupStruct(place->name);
    if (const ExprCall* call = as<ExprCall>(value)) {
        if (const StructType* built = table.lookupStruct(call->callee)) return built;
    }
    const TypeRefNamed* result = as<TypeRefNamed>(callResultRef(value));
    return result ? table.lookupStruct(result->name) : nullptr;
}

bool TypeResolver::lendsFrom(const Expr& value) {
    if (const ExprGrouping* grouping = as<ExprGrouping>(value)) return lendsFrom(grouping->expr);
    if (const ExprTryPropagate* passedOn = as<ExprTryPropagate>(value)) return lendsFrom(passedOn->expr);
    if (const ExprCatchExpr* caught = as<ExprCatchExpr>(value)) return lendsFrom(caught->expr);
    return lenders.contains(nodeId(value));
}

std::vector<TypeResolver::HeldPlace> TypeResolver::placesHeldBy(const Expr& value, bool borrowed) {
    switch (value.kind()) {
        case ExprKind::Grouping: return placesHeldBy(cast<ExprGrouping>(value).expr, borrowed);
        case ExprKind::NamedArg: return placesHeldBy(cast<ExprNamedArg>(value).value, borrowed);
        case ExprKind::IfExpr: {
            std::vector<HeldPlace> places = placesHeldBy(cast<ExprIfExpr>(value).thenExpr, borrowed);
            appendAll(places, placesHeldBy(cast<ExprIfExpr>(value).elseExpr, borrowed));
            return places;
        }
        case ExprKind::Isolated: {
            const ExprIsolated& isolated = cast<ExprIsolated>(value);
            return isBorrow(isolated.op) ? placesOf(isolated.value) : std::vector<HeldPlace>{};
        }
        // What a call lends or null, with another value in place of the null.
        case ExprKind::NullCoalesce: {
            const Expr& left = cast<ExprNullCoalesce>(value).left;
            return borrowed || lendsFrom(left) ? placesOf(value) : std::vector<HeldPlace>{};
        }
        // A closure over a borrow is good for as long as the borrow is.
        case ExprKind::Lambda: {
            std::vector<HeldPlace> places;
            for (const auto& [source, mode] : table.lookupLambdaCaptures(cast<ExprLambda>(value))) {
                const HeldBorrow* known = held.borrows.get(ownerOf(table.lookupVariable(source)));
                if (known && mode != CaptureMode::COPY && mode != CaptureMode::CLONE) appendAll(places, known->places);
            }
            for (HeldPlace& place : places) place.through = {"()"};
            return places;
        }
        case ExprKind::Call: {
            // A pack with a `T&` or `T!` field holds what that field was given.
            auto built = borrowingFields.find(nodeId(value));
            if (built == borrowingFields.end()) break;
            std::vector<HeldPlace> places;
            for (const auto& [field, argument] : built->second) {
                std::vector<HeldPlace> given = placesHeldBy(argument, true);
                for (HeldPlace& place : given) place.through.insert(place.through.begin(), "." + field);
                appendAll(places, given);
            }
            return places;
        }
        default: break;
    }
    return borrowed ? placesOf(value) : std::vector<HeldPlace>{};
}

bool TypeResolver::holdsPlace(const IrType& type) {
    if (const IrTypeNullable* optional = irAs<IrTypeNullable>(type)) return holdsPlace(optional->inner);
    if (const IrTypeNamed* named = irAs<IrTypeNamed>(type)) return !table.lookupEnum(named->name) || table.lookupSlot(named->name);
    return leavesItsPlace(type) || irIs<IrTypeFunction>(type) || irIs<IrTypeAny>(type);
}

void TypeResolver::holdBorrow(const std::string& name, std::vector<HeldPlace> places) {
    const VariableSymbol* symbol = ownerOf(table.lookupVariable(name));
    if (!symbol) return;
    held.ended.remove(symbol);
    held.borrows.remove(symbol);
    for (HeldUses& uses : held.uses) uses.renewed.insert(symbol);
    places.erase(std::remove_if(places.begin(), places.end(), [&](const HeldPlace& place) { return place.root == symbol; }), places.end());
    if (places.empty() || !holdsPlace(symbol->type)) return;
    held.borrows.set(symbol, HeldBorrow{std::move(places), symbol->type, table.variableScopeIndex(name).value_or(0)});
}

void TypeResolver::checkHeldBorrow(const std::string& name, int32_t line) {
    if (held.borrows.size() == 0) return;
    const VariableSymbol* symbol = ownerOf(table.lookupVariable(name));
    if (!symbol || !held.borrows.contains(symbol)) return;
    for (HeldUses& uses : held.uses) {
        if (!uses.renewed.contains(symbol) && !uses.lines.contains(symbol)) uses.lines.set(symbol, line);
    }
    if (const EndedBorrow* ended = held.ended.get(symbol)) {
        reportEnded(name, *ended, line);
        // Said once.
        held.borrows.remove(symbol);
    }
}

void TypeResolver::reportEnded(const std::string& name, const EndedBorrow& ended, int32_t line) {
    errors.push_back("line " + str(line) + ": '" + name + "' borrows something that may be gone - line " + str(ended.line) + " " + ended.what +
                     "; use '" + name + "' before that, borrow it again after it, or keep a copy made with '.clone()'");
}

bool TypeResolver::endsBorrowOf(const HeldPlace& place, const IrType& type, const PlaceChanged& change, bool whereItIs) {
    bool array = isArray(type) && !whereItIs;
    for (const HeldPlace& changed : change.places) {
        if (changed.inside || changed.root != place.root) continue;
        // Another value in the place of one that only holds a borrow leaves what that borrows as it is.
        if (!changed.through.empty() && change.kind != ChangeKind::PASSED) continue;
        size_t shared = std::min(changed.steps.size(), place.steps.size());
        bool meets = true;
        for (size_t i = 0; i < shared && meets; i++) meets = mayMeet(changed.steps[i], place.steps[i]);
        if (!meets) continue;
        // Lent by a call: anything of its type that changes there may be what it borrows. What another call is given to change
        // counts where its type tells of an array of such values.
        if (place.inside) {
            if (change.kind == ChangeKind::PASSED && !array ? keepsArrayOf(change.type, type) : mayHold(change.type, type)) return true;
            continue;
        }
        if (changed.steps.size() > place.steps.size()) continue;
        switch (change.kind) {
            case ChangeKind::RESIZED:
            case ChangeKind::REPLACED: return true;
            // What the call is given it may change, but not where that is; an array inside it may move, and its elements with it.
            case ChangeKind::PASSED:
                if (array && place.steps.size() > changed.steps.size()) return true;
                if (std::any_of(place.steps.begin() + (std::ptrdiff_t)changed.steps.size(), place.steps.end(), isElement)) return true;
                break;
        }
    }
    return false;
}

void TypeResolver::placeChanged(ChangeKind kind, const Expr& place, const IrType& type, const std::string& what, int32_t line) {
    if (kind != ChangeKind::PASSED && !holdsPlace(type)) return;
    placeChanged(PlaceChanged{kind, placesOf(place), type, EndedBorrow{what, line}});
}

void TypeResolver::collectionChanged(const ExprMethodCall& call, const IrType& element) {
    static const std::vector<std::pair<const char*, const char*>> changes{
        {"add", "adds to"}, {"put", "puts into"}, {"insert", "inserts into"}, {"fill", "makes room in"}, {"remove", "removes from"},
        {"removeAt", "removes from"}, {"removeFirst", "removes from"}, {"removeLast", "removes from"}, {"pop", "removes from"}, {"clear", "clears"}};
    for (const auto& [name, verb] : changes) {
        if (call.name == name) placeChanged(ChangeKind::RESIZED, call.target, element, std::string(verb) + " '" + borrowSpelling(call.target) + "'", call.line);
    }
}

void TypeResolver::variableReplaced(const std::string& name, const IrType& type, int32_t line) {
    const VariableSymbol* symbol = ownerOf(table.lookupVariable(name));
    if (!symbol || !holdsPlace(type)) return;
    placeChanged(PlaceChanged{ChangeKind::REPLACED, {HeldPlace{symbol, {}, false}}, type, EndedBorrow{"replaces '" + name + "'", line}});
}

void TypeResolver::elementReplaced(const StmtIndexAssign& stmt, const IrType& element) {
    if (!holdsPlace(element)) return;
    std::vector<HeldPlace> places = placesOf(stmt.target);
    const ExprIntLiteral* literal = as<ExprIntLiteral>(stmt.index);
    for (HeldPlace& place : places) {
        stepInto(place, literal ? "[" + str(literal->value) + "]" : "[]");
    }
    std::string what = "replaces an element of '" + borrowSpelling(stmt.target) + "'";
    placeChanged(PlaceChanged{ChangeKind::REPLACED, std::move(places), element, EndedBorrow{what, stmt.line}});
}

void TypeResolver::fieldReplaced(const Expr& target, const std::string& field, const IrType& type, int32_t line) {
    if (!holdsPlace(type)) return;
    std::vector<HeldPlace> places;
    for (HeldPlace& place : placesOf(target)) {
        if (stepInto(place, "." + field)) places.push_back(std::move(place));
    }
    placeChanged(PlaceChanged{ChangeKind::REPLACED, std::move(places), type, EndedBorrow{"replaces '" + borrowSpelling(target) + "." + field + "'", line}});
}

void TypeResolver::checkArgumentsStillThere(const std::vector<CallBorrow>& borrows, int32_t line) {
    for (const CallBorrow& borrow : borrows) {
        if (!borrow.gives) checkStillThere(borrowedPlace(borrow.value), storedPlaceType(borrowedPlace(borrow.value)), borrow.changesBefore, line, borrow.exclusive);
    }
}

void TypeResolver::checkLentTarget(const Expr& target, const IrType& type, size_t since, int32_t line) {
    if (since >= held.changes.size()) return;
    // A place the code spells out is found once the value is there; what a call lent was found before.
    std::vector<HeldPlace> places = placesOf(target);
    if (std::any_of(places.begin(), places.end(), [](const HeldPlace& place) { return place.inside; })) checkStillThere(target, type, since, line);
}

void TypeResolver::closureChanges(const VariableSymbol* closure, const std::string& name, const IrTypeFunction& type, const std::vector<Expr>& args, int32_t line) {
    auto given = [&](const Expr& place, const std::string& how) {
        placeChanged(ChangeKind::PASSED, place, storedPlaceType(place), how + " '" + borrowSpelling(place) + "' to '" + name + "', which may change it", line);
    };
    // What a `T!` parameter is given the call itself has counted; of any other the type says nothing, so only a borrow
    // written at the call is known.
    for (size_t i = 0; i < args.size(); i++) {
        if (type.exclusive.contains((int32_t)i)) continue;
        const ExprIsolated* written = as<ExprIsolated>(args[i]);
        if (written && (written->op == OwnershipOp::BORROW || written->op == OwnershipOp::LEND)) given(written->value, "gives");
    }
    for (const ClosureBorrow& borrow : closureBorrowsOf(closure)) {
        const VariableSymbol* source = borrow.mode == CaptureMode::MUTABLE ? ownerOf(table.lookupVariable(borrow.source)) : nullptr;
        if (!source) continue;
        std::vector<HeldPlace> places{HeldPlace{source, {}, false}};
        placeChanged(PlaceChanged{ChangeKind::PASSED, std::move(places), source->type, EndedBorrow{"calls '" + name + "', which may change '" + borrow.source + "'", line}});
    }
}

void TypeResolver::callChanges(const std::vector<CallBorrow>& borrows, const std::string& callee, int32_t line) {
    for (const CallBorrow& borrow : borrows) {
        if (!borrow.exclusive && borrow.gives != OwnershipOp::LEND) continue;
        Expr place = borrowedPlace(borrow.value);
        std::string what = borrow.parameter ? "gives '" + borrowSpelling(place) + "' to '" + callee + "', which may change it"
                                            : "calls '" + callee + "' on '" + borrowSpelling(place) + "', which may change it";
        placeChanged(ChangeKind::PASSED, place, storedPlaceType(place), what, line);
    }
}

void TypeResolver::placeChanged(PlaceChanged change) {
    // What only a call can tell where it is was borrowed for writing where that call was made.
    if (std::all_of(change.places.begin(), change.places.end(), [](const HeldPlace& place) { return place.inside; })) return;
    for (const auto& [symbol, borrow] : held.borrows) {
        if (held.ended.contains(symbol) || !table.isInScope(*symbol)) continue;
        const IrType& type = borrow.type;
        if (!std::any_of(borrow.places.begin(), borrow.places.end(), [&](const HeldPlace& place) { return endsBorrowOf(place, type, change); })) continue;
        held.ended.set(symbol, change.ended);
        if (const int32_t* later = held.deferred.get(symbol)) reportEnded(symbol->name, change.ended, *later);
    }
    held.changes.push_back(std::move(change));
}

void TypeResolver::checkStillThere(const Expr& value, const IrType& type, size_t since, int32_t line, bool whereItIs) {
    if (since >= held.changes.size()) return;
    std::vector<HeldPlace> places = placesOf(value);
    for (size_t i = since; i < held.changes.size(); i++) {
        for (const HeldPlace& place : places) {
            if (!endsBorrowOf(place, type, held.changes[i], whereItIs)) continue;
            reportEnded(borrowSpelling(value), held.changes[i].ended, line);
            return;
        }
    }
}

bool TypeResolver::mayHold(const IrType& outer, const IrType& inner) {
    if (const IrTypeNullable* optional = irAs<IrTypeNullable>(inner)) return mayHold(outer, optional->inner);
    const IrTypeNamed* sought = irAs<IrTypeNamed>(inner);
    return typeHas(outer, [&](const IrType& type, bool) {
        if (!inner || irIs<IrTypeAny>(inner) || irIs<IrTypeAny>(type) || irEquals(type, inner)) return true;
        const IrTypeNamed* named = irAs<IrTypeNamed>(type);
        if (!named) return false;
        // A spec may be anything that implements it, and an enum may carry anything it says it does.
        return (sought && sought->name == named->name) || (!table.lookupStruct(named->name) && (table.lookupSpec(named->name) || table.lookupSlot(named->name)));
    });
}

bool TypeResolver::keepsArrayOf(const IrType& outer, const IrType& inner) {
    if (const IrTypeNullable* optional = irAs<IrTypeNullable>(inner)) return keepsArrayOf(outer, optional->inner);
    if (!inner) return false;
    // In code compiled once for every `T`, a `T` is an element of an `Array<T>`, but a `Storage<T>` does not tell which it is.
    if (!irIs<IrTypeAny>(inner) && typeHas(inner, [](const IrType& type, bool) { return irIs<IrTypeAny>(type); })) return false;
    std::string sought = shown(inner);
    return typeHas(outer, [&](const IrType& type, bool element) { return element && shown(type) == sought; });
}

bool TypeResolver::typeHas(const IrType& outer, const std::function<bool(const IrType& type, bool element)>& is) {
    std::set<std::string> open;
    std::function<bool(const IrType&, bool)> has = [&](const IrType& type, bool element) -> bool {
        if (!type) return is(IrTypes::any(), element);
        if (is(type, element)) return true;
        if (const IrTypeNullable* optional = irAs<IrTypeNullable>(type)) return has(optional->inner, element);
        if (const IrTypeArray* array = irAs<IrTypeArray>(type)) return has(array->element, true);
        if (const IrTypeSet* set = irAs<IrTypeSet>(type)) return has(set->element, true);
        if (const IrTypeMap* map = irAs<IrTypeMap>(type)) return has(map->key, true) || has(map->value, true);
        if (const IrTypePointer* pointer = irAs<IrTypePointer>(type)) return has(pointer->inner, true);
        if (const IrTypeTuple* tuple = irAs<IrTypeTuple>(type)) {
            return std::any_of(tuple->elements.begin(), tuple->elements.end(), [&](const IrType& part) { return has(part, element); });
        }
        const IrTypeNamed* named = irAs<IrTypeNamed>(type);
        const StructType* pack = named ? table.lookupStruct(named->name) : nullptr;
        if (!pack || !open.insert(shown(type) + (element ? "[]" : "")).second) return false;
        // A field that borrows holds what someone else owns.
        return std::any_of(pack->fields.begin(), pack->fields.end(), [&](const StructField& field) {
            return !azora::is<TypeRefReference>(field.typeRef) && has(fieldTypeIn(*pack, *named, field), element);
        });
    };
    return has(outer, false);
}

TypeResolver::EndedBorrows TypeResolver::endedIn(const std::function<void()>& body) {
    EndedBorrows before = held.ended;
    std::vector<std::set<const VariableSymbol*>> renewedBefore;
    for (const HeldUses& uses : held.uses) renewedBefore.push_back(uses.renewed);
    body();
    for (size_t i = 0; i < renewedBefore.size(); i++) held.uses[i].renewed = std::move(renewedBefore[i]);
    EndedBorrows ended;
    for (const auto& [symbol, how] : held.ended) {
        if (!before.contains(symbol)) ended.set(symbol, how);
    }
    held.ended = std::move(before);
    return ended;
}

void TypeResolver::endBorrows(const EndedBorrows& ended, EndedBorrows& into) {
    for (const auto& [symbol, how] : ended) {
        if (!into.contains(symbol)) into.set(symbol, how);
    }
}

void TypeResolver::noteHeldUses(const Expr& condition) {
    // The condition of a loop is read again before each turn.
    if (!condition || held.borrows.size() == 0) return;
    std::vector<std::string> told = errors;
    resolveExpr(condition);
    errors = std::move(told);
}

void TypeResolver::checkNextTurn(const EndedBorrows& ended, const HeldUses& uses, int32_t outer) {
    for (const auto& [symbol, how] : ended) {
        const int32_t* line = uses.lines.get(symbol);
        const HeldBorrow* borrow = held.borrows.get(symbol);
        if (!line || !borrow || borrow->scope >= outer || *line > how.line) continue;
        errors.push_back("line " + str(*line) + ": '" + symbol->name + "' borrows something that may be gone when this runs again - line " + str(how.line) +
                         " " + how.what + "; borrow it inside the loop, or keep a copy made with '.clone()'");
    }
}

}  // namespace azora
