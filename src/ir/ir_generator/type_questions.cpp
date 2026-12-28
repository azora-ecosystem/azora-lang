// IrGenerator: `value is T` and `value as? T`. What the value's own type answers is answered here; the rest is asked of the value
// itself: of a spec's view, which says what pack it shows, or of a variant enum's, which says its case. Nothing in an `Any` says
// what it holds once compiled: a function that asks one is called through copies made for what its calls give (see typed_copies).
#include "ir/ir_generator.h"

#include <algorithm>

#include "frontend/ast_util.h"
#include "ir/mangling.h"
#include "semantic/member_types.h"

namespace azora {

/** The type of [value], lowered from [source], or what that is known to hold when it is an `Any`. */
IrType IrGenerator::heldType(const Expr& source, const IrExpr& value) {
    IrType type = typeOf(value);
    if (!irIs<IrTypeAny>(type)) return type;
    if (const ExprGrouping* grouping = as<ExprGrouping>(source)) return heldType(grouping->expr, value);
    const ExprIdentifier* id = as<ExprIdentifier>(source);
    const VariableSymbol* variable = id ? table.lookupVariable(id->name) : nullptr;
    return variable && variable->holds ? variable->holds : type;
}

/** Whether reading [value] runs nothing, so that it may be read twice or not at all. */
bool IrGenerator::readsPlace(const IrExpr& value) {
    switch (value.kind()) {
        case IrExprKind::Member: return readsPlace(cast<IrExprMember>(value).target);
        case IrExprKind::TupleAccess: return readsPlace(cast<IrExprTupleAccess>(value).target);
        case IrExprKind::Var:
        case IrExprKind::IntLiteral:
        case IrExprKind::DoubleLiteral:
        case IrExprKind::StringLiteral:
        case IrExprKind::BoolLiteral:
        case IrExprKind::CharLiteral:
            return true;
        default:
            return false;
    }
}

/** Whether a value of the type [held] is an [asked], where the types tell: none for a value that has to be asked. */
std::optional<bool> IrGenerator::knownToBe(const IrType& held, const IrType& asked) {
    if (irIs<IrTypeAny>(held) || irIs<IrTypeVariant>(held)) return std::nullopt;
    const IrTypeNamed* from = irAs<IrTypeNamed>(held);
    const IrTypeNamed* to = irAs<IrTypeNamed>(asked);
    if (!from || !to) return irEquals(held, asked);
    if (from->name == to->name) {
        // A type inferred without its arguments may be any of them.
        for (size_t i = 0; i < from->args.size() && i < to->args.size(); i++) {
            const IrType& own = from->args[i];
            const IrType& other = to->args[i];
            if (own && other && !irIs<IrTypeAny>(own) && !irIs<IrTypeAny>(other) && !irEquals(own, other)) return false;
        }
        return true;
    }
    if (table.lookupSpec(from->name)) return std::nullopt;
    if (const auto* cases = table.lookupSlot(from->name)) {
        bool isCase = std::any_of(cases->begin(), cases->end(), [&](const auto& each) { return each.first == to->name; });
        return isCase ? std::nullopt : std::optional<bool>(false);
    }
    if (!table.lookupStruct(from->name) && !table.lookupEnum(from->name)) return std::nullopt;
    return table.lookupSpec(to->name) && table.conformsTo(from->name, to->name);
}

/**
 * The type names `value is [typeName]` holds for, any one of them: the name
 * itself, but for a value of a spec asked about a spec, every pack that
 * implements both, perhaps none. Such a value knows its pack and not the specs
 * the pack implements.
 */
std::vector<std::string> IrGenerator::namesPassingIs(const IrType& valueType, const std::string& typeName) {
    const IrTypeNamed* spec = irAs<IrTypeNamed>(valueType);
    if (!spec || !table.lookupSpec(spec->name) || !table.lookupSpec(typeName)) return {typeName};
    auto implements = [&](const std::string& pack, const std::string& wanted) {
        for (const TraitConformance& c : table.allConformances()) {
            if (c.isDecorator || c.typeName != pack) continue;
            for (const std::string& name : table.specAndAncestors(c.contractName)) {
                if (name == wanted) return true;
            }
        }
        return false;
    };
    std::vector<std::string> packs;
    OrderedSet<std::string> seen;
    for (const TraitConformance& c : table.allConformances()) {
        if (c.isDecorator || !table.lookupStruct(c.typeName) || !seen.add(c.typeName)) continue;
        if (implements(c.typeName, spec->name) && implements(c.typeName, typeName)) packs.push_back(c.typeName);
    }
    return packs;
}

/** Whether [value], known to be a [held], is a [typeName]: read more than once where it may be null. */
IrExpr IrGenerator::isOf(const IrExpr& value, const IrType& held, const std::string& typeName) {
    if (const IrTypeNullable* optional = irAs<IrTypeNullable>(held)) {
        IrExpr there = make(arena, IrExprBinary{value, IrBinaryOp::NEQ, var("__null", IrTypes::any()), IrTypes::boolean()});
        IrExpr is = isOf(make(arena, IrExprNumCast{value, optional->inner}), optional->inner, typeName);
        if (const IrExprBoolLiteral* known = as<IrExprBoolLiteral>(is)) return known->value ? there : is;
        return make(arena, IrExprBinary{there, IrBinaryOp::AND, is, IrTypes::boolean()});
    }
    TypeRefNamed asked;
    asked.name = typeName;
    if (std::optional<bool> known = knownToBe(held, resolveType(make(arena, std::move(asked))))) return make(arena, IrExprBoolLiteral{*known});
    std::vector<IrExpr> args{value};
    for (const std::string& name : namesPassingIs(held, typeName)) args.push_back(make(arena, IrExprStringLiteral{name}));
    return call("__isCheck", args, IrTypes::boolean());
}

IrExpr IrGenerator::lowerIsCheck(const ExprIsCheck& expr) {
    IrExpr value = lowerExpr(expr.expr);
    IrType held = heldType(expr.expr, value);
    // `x is Int` carries the scope-qualified name; the runtime compares against the declared name.
    std::string typeName = table.canonicalTypeName(expr.typeName);
    IrExpr seen = irEquals(typeOf(value), held) ? value : make(arena, IrExprNumCast{value, held});
    IrExpr answer = isOf(seen, held, typeName);
    const IrExprCall* asked = as<IrExprCall>(answer);
    if (readsPlace(value) || (asked && asked->name == "__isCheck")) return answer;
    return call(typeQuestion(typeOf(value), held, typeName, IrType{}), {value}, IrTypes::boolean());
}

/**
 * `value as? T`: the value where it is a `T`, or null. It is lent, as what a function declared to answer a `T&?` answers is,
 * and that is what does it: a helper of its own for each pair of types.
 */
IrExpr IrGenerator::checkedCast(const ExprCast& expr, const IrExpr& value, const IrType& target) {
    const TypeRefNullable* optional = as<TypeRefNullable>(expr.targetType);
    const TypeRef& written = optional ? optional->inner : expr.targetType;
    const IrTypeNullable* maybe = irAs<IrTypeNullable>(target);
    IrType found = maybe ? maybe->inner : target;
    IrType result = make(arena, IrTypeNullable{found});
    IrType held = heldType(expr.expr, value);
    // A pack is seen through a spec it implements by a view made here, as `value as Spec` makes one.
    const IrTypeNamed* pack = irAs<IrTypeNamed>(held);
    const IrTypeNamed* spec = irAs<IrTypeNamed>(found);
    if (pack && spec && table.lookupSpec(spec->name) && !table.lookupSpec(pack->name) && knownToBe(held, found) == true) {
        IrExpr seen = irEquals(typeOf(value), held) ? value : make(arena, IrExprNumCast{value, held});
        return make(arena, IrExprNumCast{make(arena, IrExprNumCast{seen, found}), result});
    }
    const TypeRefNamed* named = as<TypeRefNamed>(written);
    std::string asked = named ? table.canonicalTypeName(named->name) : displayName(written);
    return call(typeQuestion(typeOf(value), held, asked, found), {value}, result);
}

/** The helper that asks a value [given] as one type, and known to be a [held], whether it is an [asked], answering it as a [found] if `as?` does. */
std::string IrGenerator::typeQuestion(const IrType& given, const IrType& held, const std::string& asked, const IrType& found) {
    std::string key = typeKey(given) + " " + typeKey(held) + " " + (found ? "as? " + typeKey(found) : "is " + asked);
    if (const TypeQuestion* known = typeQuestions.get(key)) return known->name;
    TypeQuestion question{"__type_question_" + std::to_string(typeQuestions.size()), given, held, asked, found};
    auto lent = [&](const IrType& type) -> TypeRef { return make(arena, TypeRefReference{RefKind::BORROWED, typeRefOf(arena, type)}); };
    FunctionSymbol symbol;
    symbol.name = question.name;
    symbol.params = {{"value", given}};
    symbol.paramNames = {"value"};
    symbol.paramTypeRefs = {lent(given)};
    symbol.sharedParams.add(0);
    symbol.returnType = found ? IrType(make(arena, IrTypeNullable{found})) : IrTypes::boolean();
    symbol.returnTypeRef = found && table.castLends(found) ? TypeRef(make(arena, TypeRefNullable{lent(found)})) : typeRefOf(arena, symbol.returnType);
    table.defineFunction(std::move(symbol));
    typeQuestions.set(key, question);
    return question.name;
}

/** The body that answers [question] of [value], known to be a [held]. */
std::vector<IrStmt> IrGenerator::typeAnswer(const IrExpr& value, const IrType& held, const TypeQuestion& question) {
    if (!question.found) return {make(arena, IrStmtReturn{isOf(value, held, question.asked)})};
    IrStmt none = make(arena, IrStmtReturn{lowerExpr(make(arena, ExprNullLiteral{}))});
    if (const IrTypeNullable* optional = irAs<IrTypeNullable>(held)) {
        IrExpr there = make(arena, IrExprBinary{value, IrBinaryOp::NEQ, var("__null", IrTypes::any()), IrTypes::boolean()});
        return {make(arena, IrStmtIf{there, typeAnswer(make(arena, IrExprNumCast{value, optional->inner}), optional->inner, question), std::nullopt}), none};
    }
    IrStmt found = make(arena, IrStmtReturn{irEquals(typeOf(value), question.found) ? value : make(arena, IrExprNumCast{value, question.found})});
    if (std::optional<bool> known = knownToBe(held, question.found)) return {*known ? found : none};
    return {make(arena, IrStmtIf{isOf(value, held, question.asked), {found}, std::nullopt}), none};
}

/** The helpers `is` and `as?` asked for. */
std::vector<IrTopLevel> IrGenerator::typeQuestionFunctions() {
    std::vector<IrTopLevel> out;
    for (const auto& [key, question] : typeQuestions) {
        IrExpr value = var("value", question.given);
        if (!irEquals(question.given, question.held)) value = make(arena, IrExprNumCast{value, question.held});
        IrFunction function{question.name, {{"value", question.given}}, question.found ? IrType(make(arena, IrTypeNullable{question.found})) : IrTypes::boolean(),
                            typeAnswer(value, question.held, question)};
        if (irIs<IrTypeAny>(question.given) || table.castLends(question.given)) function.refParams.add(0);
        out.push_back(make(arena, IrTopLevelFunc{std::move(function)}));
    }
    return out;
}

}  // namespace azora
