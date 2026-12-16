// IrGenerator: variant enums compared - `==` between two values of one, and the
// values a `when` over one is matched against.
//
// A value of a variant enum is a block that holds its case and then its
// payload, and two values are two blocks: their addresses say nothing. They are
// equal when they are the same case and each part of one's payload equals the
// other's by that part's own `==`. Like a tuple's, the comparison is a generated
// helper (StructuralHelper), one per enum a program compares; one for an
// optional value answers for an absent one first. An `==` the enum declares
// itself is called instead.
#include "ir/ir_generator.h"

#include "frontend/ast_util.h"
#include "ir/mangling.h"
#include "semantic/member_types.h"

#include <algorithm>
#include <functional>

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
 * What tells [type] from the others a helper or a witness descriptor is made
 * for. A generic pack's values carry what describes their type arguments, so
 * its name is enough; a generic variant enum's carry none, so its arguments
 * are part of it.
 */
std::string IrGenerator::typeKey(const IrType& type) {
    std::function<bool(const IrType&)> told = [&](const IrType& t) -> bool {
        switch (t.kind()) {
            case IrTypeKind::Named: return !irCast<IrTypeNamed>(t).args.empty() && variantEnumOf(t);
            case IrTypeKind::Nullable: return told(irCast<IrTypeNullable>(t).inner);
            case IrTypeKind::Array: return told(irCast<IrTypeArray>(t).element);
            case IrTypeKind::Tuple: {
                const std::vector<IrType>& elements = irCast<IrTypeTuple>(t).elements;
                return std::any_of(elements.begin(), elements.end(), told);
            }
            default: return false;
        }
    };
    return told(type) ? shown(type) : toString(type);
}

/**
 * `a == b` for two values of one variant enum, either of them optional. None
 * for any other operands, and for two present values of an enum that declares
 * its own `==`.
 */
IrExpr IrGenerator::variantEqual(const IrExpr& a, const IrExpr& b) {
    const IrTypeNamed* left = variantEnumOf(typeOf(a));
    const IrTypeNamed* right = variantEnumOf(typeOf(b));
    if (!left || !right || left->name != right->name) return IrExpr{};
    // A case written in place does not say the enum's type arguments; the other side does.
    IrType type(const_cast<IrTypeNamed*>(left->args.empty() ? right : left));
    if (irIs<IrTypeNullable>(typeOf(a)) || irIs<IrTypeNullable>(typeOf(b))) type = make(arena, IrTypeNullable{type});
    else if (declaresEqual(*left)) return IrExpr{};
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
    if (const IrTypeNullable* nullable = irAs<IrTypeNullable>(type)) {
        const IrType& held = nullable->inner;
        if ((irIs<IrTypeNamed>(held) || irIs<IrTypeTuple>(held) || irIs<IrTypeArray>(held)) && comparedByValue(held)) {
            return structuralCall(StructuralKind::EQUAL, type, {var(resolveName(a), type), var(resolveName(b), type)}, IrTypes::boolean());
        }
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
    auto declared = variantDecls.find(type.name);
    const TopLevelSlot* decl = declared == variantDecls.end() ? nullptr : declared->second;
    OrderedSet<std::string> params;
    OrderedMap<std::string, TypeRef> arguments;
    for (size_t i = 0; decl && i < decl->typeParams.size(); i++) {
        params.add(decl->typeParams[i]);
        if (i < type.args.size()) arguments.set(decl->typeParams[i], typeRefOf(arena, type.args[i]));
    }
    std::vector<IrWhenBranch> branches;
    for (size_t c = 0; c < cases.size(); c++) {
        const auto& [name, payload] = cases[c];
        std::vector<IrStmt> same;
        IrExpr all;
        std::vector<std::string> bound[2];
        std::vector<IrType> held;
        for (size_t i = 0; i < payload.size(); i++) {
            IrType part = payload[i];
            IrType cell = part;
            // A payload that is one of the enum's type parameters is held erased, and compared as the argument given for it.
            if (!params.empty()) {
                TypeRef written = decl->variants[c].payloadTypes[i];
                const TypeRefNullable* optional = as<TypeRefNullable>(written);
                const TypeRefNamed* param = as<TypeRefNamed>(optional ? optional->inner : written);
                if (param && param->args.empty() && params.contains(param->name)) {
                    cell = resolveType(written, params);
                    part = arguments.contains(param->name) ? resolveType(substituteTypeParams(written, arguments)) : cell;
                }
            }
            // No `==` compares it: the same value, whatever it is.
            bool opaque = !comparable(part);
            if (opaque) cell = part = IrTypes::any();
            held.push_back(cell);
            std::string suffix = std::to_string(c) + "_" + std::to_string(i);
            std::string sources[2] = {"__left" + suffix, "__right" + suffix};
            IrExpr values[2];
            for (size_t side = 0; side < 2; side++) {
                VariableSymbol local;
                local.name = sources[side];
                local.type = cell;
                table.defineVariable(local);
                bound[side].push_back(registerName(local.name));
                values[side] = var(bound[side].back(), cell);
            }
            IrExpr equal;
            if (opaque) equal = make(arena, IrExprBinary{values[0], IrBinaryOp::EQ, values[1], IrTypes::boolean()});
            else if (irEquals(cell, part)) equal = equalLocals(part, sources[0], sources[1]);
            else equal = equalAs(same, part, intoNullable(values[0], part), intoNullable(values[1], part), "__typed" + suffix + "_");
            all = all ? IrExpr(make(arena, IrExprBinary{all, IrBinaryOp::AND, equal, IrTypes::boolean()})) : equal;
        }
        same.push_back(make(arena, IrStmtReturn{all ? all : IrExpr(make(arena, IrExprBoolLiteral{true}))}));
        auto isCase = [&](size_t side) -> IrExpr { return make(arena, IrExprSlotPattern{type.name, name, bound[side], held}); };
        IrStmt other = make(arena, IrStmtWhen{b, {IrWhenBranch{{isCase(1)}, std::move(same)}}, std::nullopt});
        branches.push_back(IrWhenBranch{{isCase(0)}, {other}});
    }
    return {make(arena, IrStmtWhen{a, std::move(branches), std::nullopt}), make(arena, IrStmtReturn{make(arena, IrExprBoolLiteral{false})})};
}

/**
 * [pattern] of a `when` over a value of [type]: a case without a payload, named
 * in place, matches any value that is that case.
 */
IrExpr IrGenerator::casePattern(const IrExpr& pattern, const IrType& type) {
    const IrTypeNamed* variant = variantEnumOf(type);
    const IrExprStructCtor* built = as<IrExprStructCtor>(pattern);
    if (!variant || !built || built->name != variant->name || built->args.size() != 1) return pattern;
    return make(arena, IrExprSlotPattern{built->name, cast<IrExprStringLiteral>(built->args[0]).value, {}, {}});
}

/**
 * A `when` over [scrutinee], a value of a variant enum, with a pattern that is
 * another value of it: the branches are tried in turn, a case by its name and a
 * value by `==`. None when no pattern is one.
 */
IrStmt IrGenerator::lowerVariantWhen(const IrExpr& scrutinee, const std::vector<IrWhenBranch>& branches,
                                     const std::optional<std::vector<IrStmt>>& elseBranch) {
    IrType type = typeOf(scrutinee);
    if (!variantEnumOf(type)) return IrStmt{};
    auto isValue = [&](const IrExpr& pattern) { return !is<IrExprSlotPattern>(pattern) && variantEnumOf(typeOf(pattern)); };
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
        if (IrExpr equal = variantEqual(subject, pattern)) return equal;
        // The enum's own `==`, which the helper for an optional value calls.
        return variantEqual(intoNullable(subject, make(arena, IrTypeNullable{type})), pattern);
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
