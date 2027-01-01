// TypeResolver: what a value borrows that ends before the value might.
//
// A borrow is good for as long as what it shows. A local ends with its block and a temporary with its statement, so a
// function cannot answer a borrow of either, nor a pack, a tuple, a variant or an array that holds one, and nothing that
// lives longer can keep it. A call that hands back a borrow, or something that holds one, hands back a part of what it was
// lent, or a borrow it was given: that is as far as a signature tells.
#include "semantic/type_resolver.h"

#include "base/collections.h"
#include "base/text.h"
#include "frontend/ast_util.h"

#include <algorithm>

namespace azora {

void TypeResolver::Passing::add(const Passing& more) {
    temporary = temporary || more.temporary;
    for (const VariableSymbol* local : more.locals) {
        if (std::find(locals.begin(), locals.end(), local) == locals.end()) locals.push_back(local);
    }
}

/** What ends when the place [symbol] names does, or - not [borrowed] - what the value in it borrows. */
TypeResolver::Passing TypeResolver::passingOf(const VariableSymbol* symbol, bool borrowed) {
    symbol = ownerOf(symbol);
    if (!symbol) return {};
    if (auto known = bindingShows.find(symbol); known != bindingShows.end()) return borrowed ? known->second.place : known->second.held;
    // A global is there for as long as the program.
    return borrowed && table.scopeIndexOf(*symbol) != 0 ? Passing{false, {symbol}} : Passing{};
}

TypeResolver::Passing TypeResolver::passingIn(const Expr& value, bool borrowed) {
    if (!value) return {};
    auto either = [&](const Expr& a, const Expr& b) {
        Passing shown = passingIn(a, borrowed);
        shown.add(passingIn(b, borrowed));
        return shown;
    };
    // A value made here, with borrows of [lent] in it and [kept] stored as they are.
    auto made = [&](const std::vector<Expr>& kept) {
        Passing shown{borrowed, {}};
        if (auto fields = borrowingFields.find(nodeId(value)); fields != borrowingFields.end()) {
            for (const auto& entry : fields->second) shown.add(passingIn(entry.second, true));
        }
        for (const Expr& each : kept) shown.add(passingIn(each, false));
        return shown;
    };
    // A part of [target]: its own, unless the part is a borrow [target] holds.
    auto partOf = [&](const Expr& target, bool lent) {
        if (lent) return passingHeldBy(target);
        if (borrowed) return passingIn(target, true);
        return borrowsIn(typeAt(value), declaredRefOf(value)).empty() ? Passing{} : passingIn(target, false);
    };
    switch (value.kind()) {
        case ExprKind::Grouping: return passingIn(cast<ExprGrouping>(value).expr, borrowed);
        case ExprKind::NamedArg: return passingIn(cast<ExprNamedArg>(value).value, borrowed);
        case ExprKind::TryPropagate: return passingIn(cast<ExprTryPropagate>(value).expr, borrowed);
        case ExprKind::Isolated: return passingIn(cast<ExprIsolated>(value).value, borrowed || isBorrow(cast<ExprIsolated>(value).op));
        case ExprKind::IfExpr: return either(cast<ExprIfExpr>(value).thenExpr, cast<ExprIfExpr>(value).elseExpr);
        case ExprKind::NullCoalesce: return either(cast<ExprNullCoalesce>(value).left, cast<ExprNullCoalesce>(value).right);
        case ExprKind::CatchExpr: return either(cast<ExprCatchExpr>(value).expr, cast<ExprCatchExpr>(value).fallback);
        case ExprKind::Identifier: return passingOf(table.lookupVariable(cast<ExprIdentifier>(value).name), borrowed);
        case ExprKind::Member: {
            const ExprMember& member = cast<ExprMember>(value);
            const StructType* pack = packAt(member.target);
            if (pack && !pack->field(member.name)) return passingInProperty(member, borrowed);
            return partOf(member.target, isLentPart(value));
        }
        case ExprKind::SafeMember: return partOf(cast<ExprSafeMember>(value).target, false);
        case ExprKind::TupleAccess: return partOf(cast<ExprTupleAccess>(value).target, isLentPart(value));
        case ExprKind::Index: {
            const Expr& target = cast<ExprIndex>(value).target;
            const TypeRefArray* array = as<TypeRefArray>(unborrowed(declaredRefOf(target)));
            return partOf(target, array && lentOrNone(array->element));
        }
        case ExprKind::ArrayLiteral: return made(cast<ExprArrayLiteral>(value).elements);
        case ExprKind::TupleLit: {
            const ExprTupleLit& tuple = cast<ExprTupleLit>(value);
            const TypeRefTuple* wanted = as<TypeRefTuple>(tuple.contextualType);
            Passing shown{borrowed, {}};
            for (size_t i = 0; i < tuple.elements.size(); i++) {
                shown.add(passingIn(tuple.elements[i], wanted && i < wanted->elements.size() && lentOrNone(wanted->elements[i])));
            }
            return shown;
        }
        case ExprKind::InferredMember: {
            const ExprInferredMember& member = cast<ExprInferredMember>(value);
            return member.ctorArgs ? made(*member.ctorArgs) : Passing{};
        }
        case ExprKind::Call:
        case ExprKind::MethodCall: {
            const ExprCall* call = as<ExprCall>(value);
            const ExprMethodCall* method = as<ExprMethodCall>(value);
            if (call && table.lookupStruct(call->callee)) return made(call->args);
            if (method && builtCases.contains(nodeId(value))) return made(method->args);
            return passingInCall(value, borrowed);
        }
        case ExprKind::Cast: return lenders.contains(nodeId(value)) ? passingInCall(value, borrowed) : Passing{};
        default: return {};
    }
}

/** `store.first`, worked out by a property: a call that is lent its receiver alone. */
TypeResolver::Passing TypeResolver::passingInProperty(const ExprMember& property, bool borrowed) {
    Expr value(const_cast<ExprMember*>(&property));
    bool lent = lentIfThere(value) != nullptr;
    // Read by value, it is a copy.
    if ((!borrowed || !lent) && borrowsIn(typeAt(value), TypeRef{}).empty()) return Passing{borrowed, {}};
    Passing shown = passingIn(property.target, true);
    shown.add(passingIn(property.target, false));
    shown.temporary = shown.temporary || (borrowed && !lent);
    return shown;
}

TypeResolver::Passing TypeResolver::passingInCall(const Expr& call, bool borrowed) {
    if (auto from = lenders.find(nodeId(call)); from != lenders.end()) {
        if (!borrowed && borrowsIn(typeAt(call), TypeRef{}).empty()) return {};
        const IrType lent = typeAt(call);
        Passing shown;
        bool found = false;
        for (const Expr& origin : from->second) {
            IrType type = typeAt(origin);
            // `at(view)`, with `func at(view: View&): Mesh& = view.at`, lends what the view shows.
            std::vector<IrType> seen = borrowsIn(type, declaredRefOf(origin));
            bool through = std::any_of(seen.begin(), seen.end(), [&](const IrType& each) { return mayLend(each, lent); });
            bool within = mayLend(type, lent);
            if (through) shown.add(passingIn(origin, false));
            if (within) shown.add(passingIn(origin, true));
            found = found || through || within;
        }
        // Where the types tell of none it may be any of them.
        for (const Expr& origin : from->second) {
            if (!found) shown.add(passingIn(origin, true));
        }
        return shown;
    }
    std::vector<IrType> seen = borrowsIn(typeAt(call), callResultRef(call));
    // What a call owns ends with the statement that made it.
    Passing shown{borrowed, {}};
    if (seen.empty()) return shown;
    if (auto given = givenTo.find(nodeId(call)); given != givenTo.end()) {
        for (const auto& [argument, lent] : given->second) {
            IrType from = typeAt(argument);
            bool lends = lent && std::any_of(seen.begin(), seen.end(), [&](const IrType& each) { return mayLend(from, each); });
            if (lends) shown.add(passingIn(argument, true));
            shown.add(passingIn(argument, false));
        }
        return shown;
    }
    // `view.clone()` shows what `view` does.
    if (const ExprMethodCall* method = as<ExprMethodCall>(call)) {
        shown.add(passingIn(method->target, false));
        for (const Expr& argument : method->args) shown.add(passingIn(argument, false));
    }
    return shown;
}

/** What a borrow that [value] holds may show, whoever owns [value] itself. */
TypeResolver::Passing TypeResolver::passingHeldBy(const Expr& value) {
    if (const ExprGrouping* grouping = as<ExprGrouping>(value)) return passingHeldBy(grouping->expr);
    if (const ExprMember* member = as<ExprMember>(value)) return passingHeldBy(member->target);
    if (const ExprTupleAccess* part = as<ExprTupleAccess>(value)) return passingHeldBy(part->target);
    if (const ExprIndex* index = as<ExprIndex>(value)) return passingHeldBy(index->target);
    Passing shown = passingIn(value, false);
    const ExprCall* call = as<ExprCall>(value);
    // Nothing is known of what a closure hands back, nor of what one shows.
    bool untold = call ? !table.lookupStruct(call->callee) && !table.lookupFunction(call->callee) : is<ExprLambda>(value);
    if (untold) shown.temporary = true;
    return shown;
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
    if (const IrTypeNamed* place = irAs<IrTypeNamed>(typeAt(value))) return table.lookupStruct(place->name);
    if (const ExprCall* call = as<ExprCall>(value)) {
        if (const StructType* built = table.lookupStruct(call->callee)) return built;
    }
    const TypeRefNamed* result = as<TypeRefNamed>(callResultRef(value));
    return result ? table.lookupStruct(result->name) : nullptr;
}

/** The type [value] resolved to; none when it is not known. */
IrType TypeResolver::typeAt(const Expr& value) {
    switch (value.kind()) {
        case ExprKind::Grouping: return typeAt(cast<ExprGrouping>(value).expr);
        case ExprKind::NamedArg: return typeAt(cast<ExprNamedArg>(value).value);
        case ExprKind::Isolated: return typeAt(cast<ExprIsolated>(value).value);
        default: break;
    }
    if (IrType place = storedPlaceType(value)) return place;
    auto found = partTypes.find(nodeId(value));
    return found == partTypes.end() ? IrType{} : found->second;
}

/** What the borrows in a value of [type] show; [stated] is its type as a declaration spells it, which tells of the `T&`s of an array. */
std::vector<IrType> TypeResolver::borrowsIn(const IrType& type, const TypeRef& stated) {
    std::vector<IrType> found;
    std::set<std::string> open;
    std::function<void(const TypeRef&)> written = [&](const TypeRef& ref) {
        if (!ref) return;
        switch (ref.kind()) {
            case TypeRefKind::Reference: {
                IrType shown = tryResolveType(cast<TypeRefReference>(ref).inner, 0);
                found.push_back(shown ? shown : IrTypes::any());
                return;
            }
            case TypeRefKind::Array: return written(cast<TypeRefArray>(ref).element);
            case TypeRefKind::Set: return written(cast<TypeRefSet>(ref).element);
            case TypeRefKind::Map: written(cast<TypeRefMap>(ref).key); return written(cast<TypeRefMap>(ref).value);
            case TypeRefKind::Nullable: return written(cast<TypeRefNullable>(ref).inner);
            case TypeRefKind::Failable: return written(cast<TypeRefFailable>(ref).ok);
            case TypeRefKind::Tuple:
                for (const TypeRef& part : cast<TypeRefTuple>(ref).elements) written(part);
                return;
            case TypeRefKind::Named:
                for (const TypeRef& argument : cast<TypeRefNamed>(ref).args) written(argument);
                return;
            default: return;
        }
    };
    std::function<void(const IrType&)> in = [&](const IrType& held) {
        if (!held) return;
        if (const IrTypeNullable* optional = irAs<IrTypeNullable>(held)) return in(optional->inner);
        if (const IrTypeArray* array = irAs<IrTypeArray>(held)) return in(array->element);
        if (const IrTypeSet* set = irAs<IrTypeSet>(held)) return in(set->element);
        if (const IrTypeMap* map = irAs<IrTypeMap>(held)) {
            in(map->key);
            return in(map->value);
        }
        if (const IrTypeTuple* tuple = irAs<IrTypeTuple>(held)) {
            for (size_t i = 0; i < tuple->elements.size(); i++) {
                if (tuple->lends(i)) found.push_back(tuple->elements[i]);
                else in(tuple->elements[i]);
            }
            return;
        }
        const IrTypeNamed* named = irAs<IrTypeNamed>(held);
        if (!named || !open.insert(shown(held)).second) return;
        for (const IrType& argument : named->args) in(argument);
        if (const StructType* pack = table.lookupStruct(named->name)) {
            for (const StructField& field : pack->fields) {
                if (lentOrNone(field.typeRef)) found.push_back(fieldTypeIn(*pack, *named, field));
                else in(fieldTypeIn(*pack, *named, field));
            }
        } else if (const TopLevelSlot* declaration = slotDeclaration(named->name)) {
            for (const SlotVariant& variant : declaration->variants) {
                for (const TypeRef& payload : variant.payloadTypes) written(payload);
            }
        }
    };
    written(stated && is<TypeRefReference>(stated) ? cast<TypeRefReference>(stated).inner : stated);
    in(type);
    return found;
}

/** Whether a borrow of [inner] may be one of something in a value of [outer], which raw memory does not tell. */
bool TypeResolver::mayLend(const IrType& outer, const IrType& inner) {
    return !outer || !inner || mayHold(outer, inner) || typeHas(outer, [](const IrType& type, bool) { return irIs<IrTypePointer>(type); });
}

/** [name], bound already, is given [value], to look at when [borrowed]. */
void TypeResolver::boundAgain(const std::string& name, const Expr& value, bool borrowed, int32_t line) {
    const VariableSymbol* symbol = ownerOf(table.lookupVariable(name));
    if (!symbol) return;
    Passing shown = passingIn(value, borrowed);
    // A repointed borrow must still be valid when the assigning block ends.
    // Follow aliases to the owner, which may live longer than the alias.
    if (borrowed) {
        std::optional<int32_t> destination = table.scopeIndexOf(*symbol);
        for (const VariableSymbol* local : shown.locals) {
            std::optional<int32_t> source = table.scopeIndexOf(*local);
            if (destination && source && *source > *destination) {
                errors.push_back("line " + str(line) + ": cannot assign a borrow of '" + local->name + "' to '" + name +
                                 "', which outlives the block that owns '" + local->name + "'");
                return;
            }
        }
    }
    // The caller's place, or a global, is there after everything here ended.
    if (!borrowed && passingOf(symbol, true).locals.empty()) return storedIn(make(arena, ExprIdentifier{name, line, 0, 0}), shown, line);
    BindingShows& known = bindingShows.try_emplace(symbol, BindingShows{Passing{false, {symbol}}, {}}).first->second;
    // Given in a block of its own it may have been given, or not.
    if (table.scopeIndexOf(*symbol) == table.scopeDepth() - 1) known.held = {}, known.place = borrowed ? Passing{} : known.place;
    known.held.add(passingIn(value, false));
    if (borrowed) known.place.add(shown);
}

/** [name] is a part of [whole]: a payload, or an element a loop walks. [lent]: a borrow that [whole] holds. */
void TypeResolver::rememberPart(const std::string& name, const Expr& whole, bool lent) {
    const VariableSymbol* symbol = table.lookupVariable(name);
    if (!symbol) return;
    Passing in = passingIn(whole, false);
    bindingShows[symbol] = BindingShows{lent ? in : passingIn(whole, true), borrowsIn(symbol->type, symbol->declaredRef).empty() ? Passing{} : in};
    if (!lent) rememberGivenPart(symbol, writeRoot(whole));
}

void TypeResolver::rememberGiven(const std::string& owner, const std::string& name) {
    const VariableSymbol* variable = table.lookupVariable(name);
    if (variable) givenParameters[variable] = GivenParameter{owner, variable};
}

bool TypeResolver::keepsUncopied(const IrType& type, const TypeRef& written) {
    if (const IrTypeNullable* optional = irAs<IrTypeNullable>(type)) {
        const TypeRefNullable* ref = written ? as<TypeRefNullable>(written) : nullptr;
        return keepsUncopied(optional->inner, ref ? ref->inner : TypeRef{});
    }
    if (const IrTypeTuple* tuple = irAs<IrTypeTuple>(type)) {
        return std::any_of(tuple->elements.begin(), tuple->elements.end(), [&](const IrType& part) { return keepsUncopied(part, TypeRef{}); });
    }
    const IrTypeNamed* named = irAs<IrTypeNamed>(type);
    const OrderedSet<int32_t>* kept = named ? table.keptArguments.get(named->name) : nullptr;
    const TypeRefNamed* ref = written ? as<TypeRefNamed>(written) : nullptr;
    return kept && std::any_of(kept->begin(), kept->end(), [&](int32_t at) {
        TypeRef argument = ref && at < (int32_t)ref->args.size() ? ref->args[(size_t)at] : TypeRef{};
        // A type parameter's values are erased: what it is named says what it can do.
        const TypeRefNamed* param = argument ? as<TypeRefNamed>(argument) : nullptr;
        if (param && currentFuncTypeParams.contains(param->name)) return !typeParamBoundBy(param->name, "Copy");
        if (at >= (int32_t)named->args.size() || irIs<IrTypeAny>(named->args[(size_t)at])) return true;
        if (const auto* borrow = as<TypeRefReference>(argument)) return borrow->kind != RefKind::BORROWED;
        const IrType& inner = named->args[(size_t)at];
        if (const auto* pack = irAs<IrTypeNamed>(inner); pack && !pack->args.empty()) {
            return !table.conformsTo(pack->name, "Copy") || keepsUncopied(inner, argument);
        }
        return !copiedByValue(inner);
    });
}

void TypeResolver::rememberGivenPart(const VariableSymbol* part, const VariableSymbol* whole) {
    auto found = givenParameters.find(whole);
    if (part && found != givenParameters.end()) givenParameters[part] = GivenParameter{found->second};
}

void TypeResolver::noteChanged(const VariableSymbol* variable, int32_t line) {
    auto found = givenParameters.find(variable);
    if (found == givenParameters.end()) return;
    const auto& [owner, whole] = found->second;
    if (keepsUncopied(whole->type, whole->declaredRef)) return;
    if (table.changedParameters.getOrPut(owner, {}).add(whole->name)) changedLines.getOrPut(owner, {}).set(whole->name, line);
}

void TypeResolver::noteRead(const VariableSymbol* variable) {
    auto found = givenParameters.find(variable);
    if (variable != changing && found != givenParameters.end()) readParameters.getOrPut(found->second.owner, {}).add(found->second.whole->name);
}

void TypeResolver::checkChangeIsRead(const std::string& owner, const std::string& name, const std::string& instead) {
    const OrderedMap<std::string, int32_t>* lines = changedLines.get(owner);
    const int32_t* line = lines ? lines->get(name) : nullptr;
    const OrderedSet<std::string>* read = readParameters.get(owner);
    if (!line || (read && read->contains(name))) return;
    const VariableSymbol* variable = table.lookupVariable(name);
    // One that is not `Copy` was given away: nobody else has it.
    if (!variable || !copiedByValue(variable->type)) return;
    std::string message = "warning: line " + str(*line) + ": the change to '" + name + "' is lost - '" + name +
                          "' is given by value, so what changes is a copy of it; " + instead;
    if (!contains(errors, message)) errors.push_back(message);
}

/** What the caller lends the body being resolved - [names], and every `T&?` of [params] - is there after it. */
void TypeResolver::rememberLentParameters(const OrderedSet<std::string>& names, const std::vector<Param>& params) {
    auto remember = [&](const std::string& name) {
        if (const VariableSymbol* symbol = table.lookupVariable(name)) bindingShows[symbol] = BindingShows{};
    };
    for (const std::string& name : names) remember(name);
    for (const Param& param : params) {
        if (lentOrNone(param.type)) remember(param.name);
    }
}

/** Whether [local] ends with the body - of a function, or of the lambda in it - that is being resolved. */
bool TypeResolver::endsWithBody(const VariableSymbol& local) {
    if (lambdaFrames.empty()) return true;
    std::optional<int32_t> scope = table.scopeIndexOf(local);
    return scope && *scope >= lambdaFrames.back().floor;
}

void TypeResolver::checkReturnedBorrow(const Expr& value, const IrType& type, int32_t line) {
    // A lambda says what it returns by what it does return, which its type cannot say is a borrow.
    bool borrowed = returnsBorrow && !lambdaReturnTypes;
    if (!borrowed && borrowsIn(type, lambdaReturnTypes ? declaredRefOf(value) : returnRef).empty()) return;
    Passing shown = passingIn(value, borrowed);
    if (shown.temporary) errors.push_back("line " + str(line) + ": cannot return a borrow of a temporary value");
    for (const VariableSymbol* local : shown.locals) {
        if (!endsWithBody(*local)) continue;
        errors.push_back("line " + str(line) + ": cannot return a borrow of '" + local->name + "', which ends with the function - return the value itself, or a copy made with '.clone()'");
        return;
    }
}

/** Something that borrows [shown] was stored in [target], a place that was there before it. */
void TypeResolver::storedIn(const Expr& target, const Passing& shown, int32_t line) {
    if (shown.locals.empty()) return;
    Passing place = passingIn(target, true);
    for (const VariableSymbol* owner : place.locals) {
        bindingShows.try_emplace(owner, BindingShows{Passing{false, {owner}}, {}}).first->second.held.add(shown);
    }
    if (!place.locals.empty() || place.temporary) return;
    for (const VariableSymbol* local : shown.locals) {
        if (!endsWithBody(*local)) continue;
        errors.push_back("line " + str(line) + ": cannot store a borrow of '" + local->name + "' in '" + borrowSpelling(target) + "', which is there after '" +
                         local->name + "' ended - store the value itself, or a copy made with '.clone()'");
        return;
    }
}

/** What a call may have stored in the places it was given to change: the borrows its other arguments hold. */
void TypeResolver::storedByCall(const FunctionSymbol& func, const std::vector<std::pair<int32_t, Expr>>& passed, int32_t line) {
    for (const auto& [index, target] : passed) {
        if (!target || !func.exclusiveParams.contains(index)) continue;
        const ExprIsolated* written = as<ExprIsolated>(target);
        const Expr& place = written ? written->value : target;
        std::vector<IrType> kept = borrowsIn(typeAt(target), declaredRefOf(target));
        if (!kept.empty()) {
            Passing shown;
            for (const auto& [other, argument] : passed) {
                if (!argument || other == index) continue;
                std::vector<IrType> given = borrowsIn(typeAt(argument), declaredRefOf(argument));
                bool fits = std::any_of(given.begin(), given.end(), [&](const IrType& each) {
                    return std::any_of(kept.begin(), kept.end(), [&](const IrType& held) { return mayLend(held, each) || mayLend(each, held); });
                });
                if (fits) shown.add(passingIn(argument, false));
            }
            storedIn(place, shown, line);
        }
        // A closure the call keeps is stored in that place, as an assignment would store it.
        for (const auto& [other, argument] : passed) {
            if (!argument || other == index) continue;
            if (func.exclusiveParams.contains(other) || func.sharedParams.contains(other)) continue;
            bool callback = false;
            if ((size_t)other < func.paramTypeRefs.size()) {
                TypeRef writtenType = func.paramTypeRefs[(size_t)other];
                while (const TypeRefReference* reference = as<TypeRefReference>(writtenType)) writtenType = reference->inner;
                const TypeRefFunction* callable = as<TypeRefFunction>(writtenType);
                callback = callable && !callable->isEscaping;
            }
            if (!callback) keepClosure(place, argument);
        }
    }
}

/** A use of [name]: what it borrows is still there. */
void TypeResolver::checkShownStillThere(const std::string& name, int32_t line) {
    const VariableSymbol* symbol = ownerOf(table.lookupVariable(name));
    auto known = bindingShows.find(symbol);
    if (known == bindingShows.end()) return;
    for (const Passing* shown : {&known->second.place, &known->second.held}) {
        for (const VariableSymbol* local : shown->locals) {
            if (table.isInScope(*local)) continue;
            errors.push_back("line " + str(line) + ": '" + name + "' borrows '" + local->name + "', which ended with the block it was declared in - declare '" +
                             local->name + "' before that block, or keep a copy made with '.clone()'");
            // Said once.
            known->second = BindingShows{};
            return;
        }
    }
}

}  // namespace azora
