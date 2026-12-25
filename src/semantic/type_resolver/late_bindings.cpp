// TypeResolver: a binding that starts without a value (Parser::valueOfWhen). Its type is what the values the branches of
// the `when` after it give meet at, as the two sides of an `if` do.
#include "semantic/type_resolver.h"

#include "base/text.h"
#include "frontend/ast_util.h"

#include <algorithm>

namespace azora {

void TypeResolver::resolveLateBinding(const StmtVarDecl& stmt) {
    VariableSymbol symbol;
    symbol.name = stmt.name;
    symbol.mutable_ = true;
    symbol.type = IrTypes::nothing();
    if (stmt.type.isExplicit()) {
        // What the value is for has the same type written on it, and reports it.
        size_t reported = errors.size();
        IrType declared = tryResolveType(stmt.type.ref, stmt.line);
        errors.resize(std::min(errors.size(), reported));
        symbol.type = declared ? declared : IrTypes::any();
        symbol.nonNullGeneric = isNonNullGenericPosition(stmt.type.ref);
        symbol.declaredRef = stmt.type.ref;
        table.defineLateBinding(stmt, {symbol.type, symbol.declaredRef});
    }
    table.defineVariable(std::move(symbol));
    lateValues[table.lookupVariable(stmt.name)] = LateValue{&stmt};
}

/** The type of [value], given to the binding [late] has not settled: resolved where a literal and a `.Name` read as what is known. */
IrType TypeResolver::resolveLateValue(LateValue& late, const VariableSymbol& symbol, const Expr& value) {
    if (late.binding->type.isExplicit()) {
        seedExpectedValue(value, symbol.type);
        return resolveExpr(value);
    }
    if (late.given.empty() && !is<ExprLambda>(value) && takesItsTypeFromContext(value)) {
        errors.push_back("line " + str(value.line()) + ": nothing here says what type this value of the 'when' has - its branches run before the "
                         "statement it stands in, so name the value first, with its type: 'fin value: Type = when …'");
        late.failed = true;
        return IrType{};
    }
    if (!late.given.empty()) seedExpectedValue(value, symbol.type);
    IrType type = resolveExpr(value);
    if (!type) late.failed = true;
    if (late.failed) return IrType{};
    late.given.push_back({value, type, declaredRefOf(value)});
    // A number written plainly reads at the type of the others, whichever comes first.
    auto held = [](const IrType& t) {
        const IrTypeNullable* optional = irAs<IrTypeNullable>(t);
        return optional ? optional->inner : t;
    };
    IrType wanted;
    for (const LateValue::Given& given : late.given) {
        if (!IrTypes::isNumeric(held(given.type))) continue;
        if (!isUntypedIntLiteral(given.value) && !isUntypedReal(given.value)) {
            wanted = held(given.type);
            break;
        }
        if (!wanted || (isUntypedReal(given.value) && !IrTypes::isFloat(wanted))) wanted = given.type;
    }
    size_t reported = errors.size();
    IrType joined;
    for (const LateValue::Given& given : late.given) {
        IrType own = wanted ? literalAdopting(given.value, given.type, wanted) : given.type;
        const IrTypeArray* before = irAs<IrTypeArray>(joined);
        const IrTypeArray* now = irAs<IrTypeArray>(own);
        if (before && now && before->size != now->size && typeArgumentsAgree(before->element, now->element)) {
            // Lists of different lengths are a list of any.
            joined = make(arena, IrTypeArray{before->element, std::nullopt});
        } else if (joined) {
            ExprIfExpr choice;
            choice.thenExpr = late.given.front().value;
            choice.elseExpr = given.value;
            choice.line = given.value.line();
            joined = joinBranches(*make(arena, choice), joined, own);
        } else {
            joined = own;
        }
        if (errors.size() == reported && !isCompatible(joined, own)) {
            errors.push_back("line " + str(given.value.line()) + ": one branch of the 'when' gives " + shown(joined) + " and this one " + shown(own));
        }
        if (errors.size() > reported) {
            late.failed = true;
            return IrType{};
        }
    }
    TypeRef ref;
    for (const LateValue::Given& given : late.given) {
        if (!given.ref || !irEquals(held(given.type), held(joined))) continue;
        bool wraps = irIs<IrTypeNullable>(joined) && !irIs<IrTypeNullable>(given.type);
        ref = wraps ? TypeRef(make(arena, TypeRefNullable{given.ref})) : given.ref;
        break;
    }
    for (const LateValue::Given& given : late.given) settleWritten(given.value, joined);
    late.lent = valueKinds(late.given.front().value).lent();
    table.settleVariable(symbol, {joined, ref, late.lent});
    table.defineLateBinding(*late.binding, {joined, ref, late.lent});
    return type;
}

/** What the binding of a `when` that [value] reads was given, once it was given something; none for any other expression. */
const TypeResolver::LateValue* TypeResolver::lateValueRead(const Expr& value) {
    std::string name = whenValueRead(value);
    auto found = name.empty() ? lateValues.end() : lateValues.find(table.lookupVariable(name));
    return found == lateValues.end() || found->second.given.empty() || found->second.failed ? nullptr : &found->second;
}

/** Numbers written plainly are read at [wanted], the type their place asks for: those a `when` in [value] gives, too. */
void TypeResolver::settleWritten(const Expr& value, const IrType& wanted) {
    if (const ExprGrouping* grouping = as<ExprGrouping>(value)) return settleWritten(grouping->expr, wanted);
    if (const ExprUnary* sign = as<ExprUnary>(value)) return settleWritten(sign->operand, wanted);
    if (const ExprIfExpr* choice = as<ExprIfExpr>(value)) {
        settleWritten(choice->thenExpr, wanted);
        return settleWritten(choice->elseExpr, wanted);
    }
    const LateValue* late = lateValueRead(value);
    const IrTypeNullable* optional = irAs<IrTypeNullable>(wanted);
    const IrType& number = optional ? optional->inner : wanted;
    if (!late || !IrTypes::isNumeric(number)) return;
    bool none = false;
    for (const LateValue::Given& given : late->given) {
        bool null = is<ExprNullLiteral>(given.value);
        none = none || null;
        if (null ? !optional : !isUntypedIntLiteral(given.value) && !(IrTypes::isFloat(number) && isUntypedReal(given.value))) return;
    }
    IrType type = none ? wanted : number;
    for (const LateValue::Given& given : late->given) {
        checkIntegerLiteral(given.value, number);
        settleWritten(given.value, number);
    }
    table.settleVariable(*table.lookupVariable(whenValueRead(value)), {type, TypeRef{}});
    table.defineLateBinding(*late->binding, {type, TypeRef{}});
}

/** Whether what [stmt] gives [late] can leave the branch: the borrow of a place that is there after it, or a value of its own. */
bool TypeResolver::checkGivenOut(LateValue& late, const StmtAssignment& stmt) {
    auto refuse = [&](const std::string& why) {
        errors.push_back("line " + str(stmt.line) + ": " + why);
        late.failed = true;
        return false;
    };
    ValueKinds kinds = valueKinds(stmt.value);
    if (kinds.exclusive) return refuse("a 'when' whose branches run statements cannot lend with '.!': change the value inside the branch");
    if (kinds.shared && (kinds.owned || !late.lent)) {
        return refuse("this branch of the 'when' lends its value and another gives one of its own; write '.clone()' where it lends");
    }
    if (!kinds.shared && late.lent) {
        return refuse("this branch of the 'when' gives a value of its own and another lends one; write '.clone()' where that one lends");
    }
    std::vector<HeldPlace> places = placesHeldBy(stmt.value, false);
    std::optional<int32_t> outer = table.variableScopeIndex(stmt.name);
    for (const HeldPlace& place : places) {
        if (table.variableScopeIndex(place.root->name) <= outer) continue;
        return refuse("'" + place.root->name + "' ends with this branch of the 'when', so its value cannot borrow it; write '.clone()', or give the value itself");
    }
    late.places.insert(late.places.end(), places.begin(), places.end());
    return true;
}

/** Whether [stmt], a `when` that is a value, has a branch for whatever it is asked about. */
void TypeResolver::checkGivesValue(const StmtWhen& stmt, const IrType& scrutineeType) {
    if (stmt.elseBranch) return;
    const IrTypeNamed* named = irAs<IrTypeNamed>(scrutineeType);
    // Those have their cases counted one by one.
    if (named && (table.lookupSlot(named->name) || table.lookupEnum(named->name))) return;
    bool yes = false;
    bool no = false;
    for (const WhenBranch& branch : stmt.branches) {
        for (const Expr& pattern : branch.patterns) {
            if (const ExprBoolLiteral* truth = as<ExprBoolLiteral>(pattern)) (truth->value ? yes : no) = true;
        }
    }
    if (irIs<IrTypeBool>(scrutineeType) && yes && no) return;
    errors.push_back("line " + str(stmt.line) + ": a 'when' used as a value needs an 'else': its branches do not cover every " + shown(scrutineeType));
}

}  // namespace azora
