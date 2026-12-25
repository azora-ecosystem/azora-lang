// IrGenerator: values compared - `==` between two values of a variant enum, or
// between two optional values, and the values a `when` over one is matched
// against.
//
// A value of a variant enum is a block that holds its case and then its
// payload, and two values are two blocks: their addresses say nothing. They are
// equal when they are the same case and each part of one's payload equals the
// other's by that part's own `==`. Like a tuple's, the comparison is a generated
// helper (StructuralHelper), one per enum a program compares. An `==` the enum
// declares itself is called instead.
//
// An optional value is the address of what it holds, or null, so two optional
// packs, tuples or arrays are compared by a helper too, which answers for an
// absent value first and then compares what the two hold by its own `==`.
#include "ir/ir_generator.h"

#include "frontend/ast_util.h"
#include "ir/mangling.h"
#include "semantic/member_types.h"

#include <algorithm>

namespace azora {

namespace {

bool isNull(const IrExpr& value) {
    const IrExprVar* v = as<IrExprVar>(value);
    return v && v->name == "__null";
}

}  // namespace

/** The variant enum [type] is, or is an optional one of; null for any other type. */
const IrTypeNamed* IrGenerator::variantEnumOf(const IrType& type) {
    const IrTypeNullable* nullable = irAs<IrTypeNullable>(type);
    const IrTypeNamed* n = irAs<IrTypeNamed>(nullable ? nullable->inner : type);
    return n && table.lookupSlot(n->name) ? n : nullptr;
}

/**
 * What case [name] of variant enum [type] holds: an `Int` in the `Some(T)` of a
 * `Maybe<Int>`. A type parameter whose argument [type] does not say is held erased.
 */
std::vector<IrType> IrGenerator::payloadsOf(const IrType& type, const std::string& name) {
    const IrTypeNamed* variant = variantEnumOf(type);
    if (!variant) return {};
    const SlotVariants& cases = *table.lookupSlot(variant->name);
    size_t at = 0;
    while (at < cases.size() && cases[at].first != name) at++;
    if (at == cases.size()) return {};
    std::vector<IrType> payloads = cases[at].second;
    auto found = variantDecls.find(table.canonicalTypeName(variant->name));
    const TopLevelSlot* declared = found == variantDecls.end() ? nullptr : found->second;
    if (!declared || declared->typeParams.empty()) return payloads;
    OrderedSet<std::string> params;
    OrderedMap<std::string, TypeRef> arguments;
    for (size_t i = 0; i < declared->typeParams.size(); i++) {
        params.add(declared->typeParams[i]);
        if (i < variant->args.size()) arguments.set(declared->typeParams[i], typeRefOf(arena, variant->args[i]));
    }
    for (size_t i = 0; i < payloads.size(); i++) payloads[i] = resolveType(substituteTypeParams(declared->variants[at].payloadTypes[i], arguments), params);
    return payloads;
}

/**
 * What tells [type] from the others a helper or a witness descriptor is made
 * for: the type with every type argument in it. Each instance of a generic
 * type is its own, because the code made for it is: a member of `Tag<Int>`
 * may be passed the descriptor of `Int`, which a call works out from the
 * arguments it knows, and a generic variant enum's values carry nothing that
 * describes theirs. It depends on the type alone, so a package's interface
 * and the program built on it key every type alike.
 */
std::string IrGenerator::typeKey(const IrType& type) { return shown(type); }

/**
 * Whether `==` on optional values of [held] compares what two present ones
 * hold, which their addresses do not tell: a variant enum, a pack that declares
 * its own `==`, or a tuple or an array whose parts are compared.
 */
bool IrGenerator::heldByValue(const IrType& held) {
    return (irIs<IrTypeNamed>(held) || irIs<IrTypeTuple>(held) || irIs<IrTypeArray>(held)) && comparedByValue(held);
}

/**
 * The type values of [a] and [b], either of them optional, are compared as,
 * when that type compares by value (heldByValue); none when they are of
 * different types or of a type compared otherwise.
 */
IrType IrGenerator::comparedAs(const IrType& a, const IrType& b) {
    auto heldOf = [](const IrType& type) -> IrType {
        const IrTypeNullable* nullable = irAs<IrTypeNullable>(type);
        return nullable ? nullable->inner : type;
    };
    IrType left = heldOf(a);
    IrType right = heldOf(b);
    IrType held;
    const IrTypeNamed* leftNamed = irAs<IrTypeNamed>(left);
    const IrTypeNamed* rightNamed = irAs<IrTypeNamed>(right);
    if (leftNamed && rightNamed) {
        if (leftNamed->name != rightNamed->name) return IrType{};
        // A value built in place does not say its type's arguments; the other side does.
        held = leftNamed->args.empty() ? right : left;
    } else if (irEquals(left, right)) {
        held = left;
    }
    return held && heldByValue(held) ? held : IrType{};
}

/**
 * `a == b` where it compares two values (comparedAs) and the operator does not
 * already: two values of one variant enum, or two values either of which is
 * optional. None for any other operands, and for two present values of an enum
 * that declares its own `==`.
 */
IrExpr IrGenerator::valueEqual(const IrExpr& a, const IrExpr& b) {
    if (isNull(a) || isNull(b)) return IrExpr{};
    IrType held = comparedAs(typeOf(a), typeOf(b));
    if (!held) return IrExpr{};
    if (!irIs<IrTypeNullable>(typeOf(a)) && !irIs<IrTypeNullable>(typeOf(b))) {
        // Two present values of any other type are compared by its own `==`, or part by part.
        const IrTypeNamed* variant = variantEnumOf(held);
        if (!variant || declaresEqual(*variant)) return IrExpr{};
        return structuralCall(StructuralKind::EQUAL, held, {a, b}, IrTypes::boolean());
    }
    IrType type = make(arena, IrTypeNullable{held});
    return structuralCall(StructuralKind::EQUAL, type, {intoNullable(a, type), intoNullable(b, type)}, IrTypes::boolean());
}

/** Answers, at the end of [body], for two optionals of which either is absent: an absent value equals only another. */
void IrGenerator::answerAbsent(std::vector<IrStmt>& body, const IrExpr& a, const IrExpr& b) {
    auto absent = [&](const IrExpr& value) -> IrExpr {
        return make(arena, IrExprBinary{value, IrBinaryOp::EQ, var("__null", IrTypes::any()), IrTypes::boolean()});
    };
    auto answer = [&](const IrExpr& value) -> IrStmt { return make(arena, IrStmtReturn{value}); };
    body.push_back(make(arena, IrStmtIf{absent(a), {answer(absent(b))}, std::nullopt}));
    body.push_back(make(arena, IrStmtIf{absent(b), {answer(make(arena, IrExprBoolLiteral{false}))}, std::nullopt}));
}

/** Whether [a] equals [b] by the `==` of [type], each bound at the end of [body] to a local [name] begins the name of. */
IrExpr IrGenerator::equalAs(std::vector<IrStmt>& body, const IrType& type, const IrExpr& a, const IrExpr& b, const std::string& name) {
    std::vector<std::string> locals;
    for (const IrExpr& value : {a, b}) {
        VariableSymbol local;
        local.name = name + std::to_string(locals.size());
        local.type = type;
        table.defineVariable(local);
        body.push_back(make(arena, IrStmtFinDecl{registerName(local.name), type, value}));
        locals.push_back(local.name);
    }
    return equalLocals(type, locals[0], locals[1]);
}

/** Whether local [a] equals local [b], both of [type], by its `==`. */
IrExpr IrGenerator::equalLocals(const IrType& type, const std::string& a, const std::string& b) {
    // What an optional holds is compared by its own `==`, which the bits of the optional do not tell.
    if (const IrTypeNullable* nullable = irAs<IrTypeNullable>(type); nullable && heldByValue(nullable->inner)) {
        return structuralCall(StructuralKind::EQUAL, type, {var(resolveName(a), type), var(resolveName(b), type)}, IrTypes::boolean());
    }
    return lowerExpr(make(arena, ExprBinary{make(arena, ExprIdentifier{a, 0}), TokenType::EQUAL_EQUAL, make(arena, ExprIdentifier{b, 0}), 0}));
}

/** The body of the `==` of optional [type], for its values [a] and [b]. */
std::vector<IrStmt> IrGenerator::optionalEqualBody(const IrTypeNullable& type, const IrExpr& a, const IrExpr& b) {
    std::vector<IrStmt> body;
    answerAbsent(body, a, b);
    IrExpr equal = equalAs(body, type.inner, make(arena, IrExprNumCast{a, type.inner}), make(arena, IrExprNumCast{b, type.inner}), "__held");
    body.push_back(make(arena, IrStmtReturn{equal}));
    return body;
}

/**
 * The body of the `==` of variant enum [type], for its values [a] and [b]: a
 * `when` over [a], whose branch for each case tests that [b] is it too and
 * compares their payloads.
 */
std::vector<IrStmt> IrGenerator::variantEqualBody(const IrTypeNamed& type, const IrExpr& a, const IrExpr& b) {
    const SlotVariants cases = *table.lookupSlot(type.name);
    std::vector<IrWhenBranch> branches;
    for (size_t c = 0; c < cases.size(); c++) {
        const std::string& name = cases[c].first;
        const std::vector<IrType> payload = payloadsOf(IrType(const_cast<IrTypeNamed*>(&type)), name);
        std::vector<IrStmt> same;
        IrExpr all;
        std::vector<std::string> bound[2];
        std::vector<IrType> held;
        for (size_t i = 0; i < payload.size(); i++) {
            IrType part = payload[i];
            // No `==` compares it: the same value, whatever it is.
            bool opaque = !comparable(part);
            if (opaque) part = IrTypes::any();
            held.push_back(part);
            std::string suffix = std::to_string(c) + "_" + std::to_string(i);
            std::string sources[2] = {"__left" + suffix, "__right" + suffix};
            IrExpr values[2];
            for (size_t side = 0; side < 2; side++) {
                VariableSymbol local;
                local.name = sources[side];
                local.type = part;
                table.defineVariable(local);
                bound[side].push_back(registerName(local.name));
                values[side] = var(bound[side].back(), part);
            }
            IrExpr equal;
            if (opaque) equal = make(arena, IrExprBinary{values[0], IrBinaryOp::EQ, values[1], IrTypes::boolean()});
            else equal = equalLocals(part, sources[0], sources[1]);
            all = all ? IrExpr(make(arena, IrExprBinary{all, IrBinaryOp::AND, equal, IrTypes::boolean()})) : equal;
        }
        same.push_back(make(arena, IrStmtReturn{all ? all : IrExpr(make(arena, IrExprBoolLiteral{true}))}));
        auto isCase = [&](size_t side) -> IrExpr { return make(arena, IrExprSlotPattern{type.name, name, bound[side], held}); };
        IrStmt other = make(arena, IrStmtWhen{b, {IrWhenBranch{{isCase(1)}, std::move(same)}}, std::nullopt});
        branches.push_back(IrWhenBranch{{isCase(0)}, {other}});
    }
    return {make(arena, IrStmtWhen{a, std::move(branches), std::nullopt}), make(arena, IrStmtReturn{make(arena, IrExprBoolLiteral{false})})};
}

/** What the values of [slot] are made of, for the passes after this one. */
IrVariantShape IrGenerator::variantShape(const TopLevelSlot& slot) {
    OrderedSet<std::string> params;
    for (const std::string& p : slot.typeParams) params.add(p);
    const SlotVariants* resolved = table.lookupSlot(slot.name);
    IrVariantShape shape{slot.name, slot.typeParams, {}, slot.isError};
    for (size_t c = 0; resolved && c < resolved->size(); c++) {
        const auto& [name, payloads] = (*resolved)[c];
        IrVariantCase known{name, {}};
        for (size_t i = 0; i < payloads.size(); i++) {
            const TypeRef& written = slot.variants[c].payloadTypes[i];
            const TypeRefNullable* optional = as<TypeRefNullable>(written);
            const TypeRefNamed* param = as<TypeRefNamed>(optional ? optional->inner : written);
            bool erased = param && param->args.empty() && params.contains(param->name);
            IrType type = params.empty() ? payloads[i] : IrTypes::resolve(arena, written);
            known.payloads.push_back(IrVariantPayload{type, erased ? resolveType(written, params) : payloads[i], borrowedRef(written)});
        }
        shape.cases.push_back(std::move(known));
    }
    return shape;
}

/**
 * [pattern] of a `when` over a value of [type], a number read as `==` reads it
 * beside such a value: `0.1` over a `Double` is the `Double` nearest 0.1, `2`
 * over a `Float` is 2.0.
 */
IrExpr IrGenerator::patternAt(const Expr& pattern, const IrType& type) {
    const IrTypeNullable* optional = irAs<IrTypeNullable>(type);
    const IrType& held = optional ? optional->inner : type;
    if (!IrTypes::isNumeric(held)) return lowerExpr(pattern);
    if (IrExpr literal = literalAtDeclaredType(pattern, held)) return literal;
    IrExpr value = lowerExpr(pattern);
    return IrTypes::isNumeric(typeOf(value)) ? coerceToFloat(value, held) : value;
}

/**
 * [pattern] of a `when` over a value of [type]: a case without a payload, named
 * in place, matches any value that is that case. A caught error is of no known
 * type, and may be of any `variant error`.
 */
IrExpr IrGenerator::casePattern(const IrExpr& pattern, const IrType& type) {
    const IrTypeNamed* variant = variantEnumOf(type);
    const IrExprStructCtor* built = as<IrExprStructCtor>(pattern);
    if (!built || built->args.size() != 1) return pattern;
    if (variant ? built->name != variant->name : !(irIs<IrTypeAny>(type) && table.lookupSlot(built->name))) return pattern;
    return make(arena, IrExprSlotPattern{built->name, cast<IrExprStringLiteral>(built->args[0]).value, {}, {}});
}

/**
 * A `when` over [scrutinee], a value compared by value (comparedAs) - of a
 * variant enum, a pack with its own `==`, a tuple or an array, or an optional
 * one - with a pattern that is another value of its type: the branches are
 * tried in turn, a case by its name and a value by `==`. None when no pattern
 * is one.
 */
IrStmt IrGenerator::lowerValueWhen(const IrExpr& scrutinee, const std::vector<IrWhenBranch>& branches,
                                   const std::optional<std::vector<IrStmt>>& elseBranch) {
    IrType type = typeOf(scrutinee);
    IrType held = comparedAs(type, type);
    if (!held) return IrStmt{};
    auto isValue = [&](const IrExpr& pattern) {
        return !is<IrExprSlotPattern>(pattern) && !isNull(pattern) && comparedAs(type, typeOf(pattern));
    };
    bool any = false;
    for (const IrWhenBranch& branch : branches) any = any || std::any_of(branch.patterns.begin(), branch.patterns.end(), isValue);
    if (!any) return IrStmt{};
    std::vector<IrStmt> out;
    IrExpr subject = scrutinee;
    if (!is<IrExprVar>(scrutinee)) {
        // The bodies are lowered already, and one may hold a subject of its own.
        std::string name = "__subject_" + std::to_string(mangledCounter++);
        out.push_back(make(arena, IrStmtFinDecl{name, type, scrutinee}));
        subject = var(name, type);
    }
    auto matches = [&](const IrExpr& pattern) -> IrExpr {
        if (isNull(pattern)) return make(arena, IrExprBinary{subject, IrBinaryOp::EQ, pattern, IrTypes::boolean()});
        if (!isValue(pattern)) return pattern;  // an `is` test
        if (IrExpr equal = valueEqual(subject, pattern)) return equal;
        // Two present values: a tuple or an array part by part.
        if (isStructural(held)) return structuralCall(StructuralKind::EQUAL, held, {subject, pattern}, IrTypes::boolean());
        // The type's own `==`, which the helper for an optional value calls.
        return valueEqual(intoNullable(subject, make(arena, IrTypeNullable{held})), pattern);
    };
    std::optional<std::vector<IrStmt>> rest = elseBranch;
    for (size_t i = branches.size(); i-- > 0;) {
        std::vector<IrExpr> cases;
        IrExpr condition;
        for (const IrExpr& pattern : branches[i].patterns) {
            if (is<IrExprSlotPattern>(pattern)) {
                cases.push_back(pattern);
                continue;
            }
            IrExpr match = matches(pattern);
            condition = condition ? IrExpr(make(arena, IrExprBinary{condition, IrBinaryOp::OR, match, IrTypes::boolean()})) : match;
        }
        if (condition) rest = std::vector<IrStmt>{make(arena, IrStmtIf{condition, branches[i].body, rest})};
        if (!cases.empty()) rest = std::vector<IrStmt>{make(arena, IrStmtWhen{subject, {IrWhenBranch{std::move(cases), branches[i].body}}, rest})};
    }
    if (rest) out.insert(out.end(), rest->begin(), rest->end());
    return out.size() == 1 ? out[0] : IrStmt(make(arena, IrStmtScope{std::move(out)}));
}

}  // namespace azora
