// IrGenerator: lowerExpr's cases for casts, `is`/`in` checks, `??`,
// identifiers, unary and binary operators. Each case is a member here; its value is lowerExpr's value and its `return` the same return.
#include "ir/ir_generator.h"

#include "base/failure.h"
#include "base/text.h"
#include "frontend/ast_util.h"
#include "frontend/token.h"
#include "ir/mangling.h"
#include "semantic/comparison_dispatch.h"
#include "semantic/optional_narrowing.h"
#include "semantic/program_passes.h"
#include "semantic/member_types.h"

namespace azora {

IrExpr IrGenerator::lowerCast(const ExprCast& expr) {
    IrType target = resolveType(expr.targetType);
    IrExpr literal = literalAtDeclaredType(expr.expr, target);
    IrExpr inner = literal ? literal : lowerExpr(expr.expr);
    // Numeric casts convert the value; pointer-carrying values cast to/from integers for FFI;
    // other casts are representation-preserving no-ops.
    auto isNumericish = [](const IrType& t) { return IrTypes::isNumeric(t) || irIs<IrTypeChar>(t); };
    auto isPointerish = [](const IrType& t) {
        const IrTypeFunction* f = irAs<IrTypeFunction>(t);
        return irIs<IrTypeString>(t) || irIs<IrTypeAny>(t) || irIs<IrTypeArray>(t) || irIs<IrTypeMap>(t) || irIs<IrTypeSet>(t) ||
               irIs<IrTypeNamed>(t) || irIs<IrTypePointer>(t) || irIs<IrTypeNullable>(t) || irIs<IrTypeTuple>(t) || (f && f->isForeign);
    };
    IrType innerType = typeOf(inner);
    // A user-declared `oper as<U> T&.(): U` takes precedence over the built-in conversions.
    std::string castMember = expr.kind == CastKind::STATIC ? "operas" : expr.kind == CastKind::DYNAMIC ? "operas?" : "operas*";
    const IrTypeNamed* targetNamed = irAs<IrTypeNamed>(target);
    std::string targetKey = targetNamed ? targetNamed->name : toString(target);
    std::optional<std::string> userCast;
    const IrTypeNamed* innerNamed = irAs<IrTypeNamed>(innerType);
    if (innerType) userCast = table.castMethod(innerNamed ? innerNamed->name : toString(innerType), castMember, targetKey);
    // `raw as? Key` - the case of a valued enum whose value is `raw`.
    if (expr.kind == CastKind::DYNAMIC && targetNamed && !irEquals(innerType, target)) {
        if (const EnumValues* values = table.lookupEnumValues(targetNamed->name)) return enumCaseOf(coerceToFloat(inner, values->type), *targetNamed);
    }
    if (userCast) {
        const FunctionSymbol* f = table.lookupFunction(*userCast);
        IrType declared = f ? f->returnType : IrType{};
        if (declared && (irIs<IrTypeAny>(declared) || irIs<IrTypeUnit>(declared))) declared = IrType{};
        // A checked cast that did not say what it returns still yields `T?`.
        IrType result = declared ? declared : expr.kind == CastKind::DYNAMIC ? IrType(make(arena, IrTypeNullable{target})) : target;
        return call(*userCast, {inner}, result);
    }
    if (expr.kind == CastKind::DYNAMIC) {
        // `x as? T` - runtime-checked downcast to `T?`.
        const TypeRefNamed* written = as<TypeRefNamed>(expr.targetType);
        return call("__dynCast", {inner, make(arena, IrExprStringLiteral{written ? written->name : displayName(expr.targetType)})},
                    make(arena, IrTypeNullable{target}));
    }
    // A custom `impl as String` conversion takes priority over the default stringify.
    if (irIs<IrTypeString>(target) && innerNamed && table.lookupMethod(innerNamed->name, "asString")) {
        return call(*table.lookupMethod(innerNamed->name, "asString"), {inner}, IrTypes::string());
    }
    if (expr.kind == CastKind::STATIC && irIs<IrTypeString>(target) && innerNamed && table.lookupEnum(innerNamed->name)) return stringifyEnum(inner);
    // `x as String` - converting cast: stringify the value as "${x}" does; `as*` never stringifies.
    if (expr.kind == CastKind::STATIC && irIs<IrTypeString>(target)) {
        return make(arena, IrExprStringTemplate{{irExprPart(irIs<IrTypeAny>(innerType) ? writtenOut(expr.expr) : rendered(inner))}});
    }
    if (irEquals(target, innerType)) return inner;
    // Upcast a concrete `pack` to a spec it implements: a representation coercion for fat-pointer boxing.
    if (expr.kind != CastKind::DYNAMIC && targetNamed && innerNamed) {
        const SpecSymbol* spec = table.lookupSpec(targetNamed->name);
        if (spec && !spec->isDecorator && table.conformsTo(innerNamed->name, targetNamed->name)) return make(arena, IrExprNumCast{inner, target});
    }
    // `x as* T` between numbers or vectors: the same bits read as a `T` (between integers that is the conversion itself).
    auto readsBits = [&](const IrType& t) { return isNumericish(t) || irIs<IrTypeVector>(t); };
    auto integral = [](const IrType& t) { return IrTypes::isInteger(t) || irIs<IrTypeChar>(t); };
    if (expr.kind == CastKind::REINTERPRET && readsBits(target) && readsBits(innerType) && !(integral(target) && integral(innerType))) {
        return call(Intrinsics::BIT_CAST, {inner}, target);
    }
    if (isNumericish(target) && isNumericish(innerType)) return make(arena, IrExprNumCast{inner, target});
    // `v as Int4` - each lane converted as a number is.
    if (irIs<IrTypeVector>(target) && irIs<IrTypeVector>(innerType)) return make(arena, IrExprNumCast{inner, target});
    // pointer -> integer / integer -> pointer (FFI)
    if (isNumericish(target) && isPointerish(innerType)) return make(arena, IrExprNumCast{inner, target});
    if (isPointerish(target) && isNumericish(innerType)) return make(arena, IrExprNumCast{inner, target});
    return inner;
}

IrExpr IrGenerator::lowerIsCheck(const ExprIsCheck& expr) {
    IrExpr inner = lowerExpr(expr.expr);
    // `x is Int` carries the scope-qualified name; the runtime compares against the declared name.
    std::string typeName = table.canonicalTypeName(expr.typeName);
    if (std::optional<bool> known = staticIsCheck(inner, typeName)) return make(arena, IrExprBoolLiteral{*known});
    std::vector<IrExpr> args{inner};
    for (const std::string& name : namesPassingIs(typeOf(inner), typeName)) args.push_back(make(arena, IrExprStringLiteral{name}));
    return call("__isCheck", args, IrTypes::boolean());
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

IrExpr IrGenerator::lowerInCheck(const ExprInCheck& expr) {
    // `x in xs` is `xs.contains(x)`, lowered as that call is.
    ExprMethodCall contains;
    contains.target = expr.collection;
    contains.name = "contains";
    contains.args = {expr.value};
    contains.line = expr.line;
    contains.column = expr.column;
    IrExpr result = lowerExpr(make(arena, std::move(contains)));
    if (expr.negated) return make(arena, IrExprUnary{IrUnaryOp::NOT, result, IrTypes::boolean()});
    return result;
}

IrExpr IrGenerator::lowerNullCoalesce(const ExprNullCoalesce& expr) {
    IrExpr left = lowerExpr(expr.left);
    // `b ?? 0` with `b: Cent?` - a literal fallback is read at what `b` holds.
    const IrTypeNullable* held = irAs<IrTypeNullable>(typeOf(left));
    IrExpr right = lowerExpr(expr.right);
    if (held) right = coerceToFloat(right, held->inner);
    return call(Intrinsics::NULL_COALESCE, {left, right}, typeOf(right));
}

IrExpr IrGenerator::lowerIdentifier(const ExprIdentifier& expr) {
    // A field default written in terms of an earlier field: the value bound just before.
    if (constructionBindings) {
        if (const IrExpr* bound = constructionBindings->get(expr.name)) return *bound;
    }
    // A member a `using` block opened stands closer than a global of the same name.
    if (table.isGlobalOnly(expr.name)) {
        for (size_t f = contextualValues.size(); f-- > 0;) {
            const ContextFrame& frame = contextualValues[f];
            if (!frame.prefersMembers) continue;
            for (const IrExpr& value : frame.values) {
                const IrTypeNamed* n = irAs<IrTypeNamed>(typeOf(value));
                const StructType* owner = n ? table.lookupStruct(n->name) : nullptr;
                if (!owner) continue;
                if (const StructField* field = owner->field(expr.name)) return make(arena, IrExprMember{value, expr.name, field->type});
            }
        }
    }
    const VariableSymbol* sym = table.lookupVariable(expr.name);
    // `Vec3f::zero` names a member of whatever `Vec3f` aliases.
    std::optional<std::string> aliased = !sym ? table.throughTypeAlias(expr.name) : std::nullopt;
    const VariableSymbol* aliasedSym = aliased ? table.lookupVariable(*aliased) : nullptr;
    if (sym) {
        IrExpr read = var(resolveName(expr.name), sym->type);
        // Proven non-null here: the read is the value the optional holds.
        if (narrowedBinding(expr.name) == sym) return make(arena, IrExprNumCast{read, irCast<IrTypeNullable>(sym->type).inner});
        return read;
    }
    if (aliasedSym) return var(resolveName(*aliased), aliasedSym->type);
    // `Vec3f::zero`: a receiver-free property is read by its name.
    const FunctionSymbol* property = table.staticProperty(expr.name);
    if (!property && aliased) property = table.staticProperty(*aliased);
    if (property) return lowerExpr(make(arena, ExprCall{property->name, {}, expr.line, expr.column, expr.length, expr.ownerArgs}));
    if (expr.name == "Unit") return irUnit();
    // Implicit self: a bare field name in a method reads the receiver's field.
    const StructField* field = nullptr;
    if (currentReceiverType) {
        if (const StructType* st = table.lookupStruct(*currentReceiverType)) field = st->field(expr.name);
    }
    if (field) {
        if (const VariableSymbol* selfSym = table.lookupVariable("self")) {
            return make(arena, IrExprMember{var(resolveName("self"), selfSym->type), expr.name, field->type});
        }
        return var(expr.name, IrTypes::any());
    }
    return var(expr.name, IrTypes::any());
}

IrExpr IrGenerator::lowerUnary(const ExprUnary& expr) {
    // `-x` for a value of a type parameter bounded by `Number` negates as the concrete type does.
    if (expr.op == TokenType::MINUS) {
        TypeRef held = declaredRefOf(expr.operand);
        if (numberParamNamed(held)) {
            IrExpr source = *witnessSources.get(cast<TypeRefNamed>(stripRef(held)).name);
            return witnessCall("__witness_negate", {source, lowerExpr(expr.operand)}, IrTypes::any());
        }
    }
    IrExpr operand = lowerExpr(expr.operand);
    IrType operandType = typeOf(operand);
    // The declared operator, if the operand's type has one.
    if (const IrTypeNamed* n = irAs<IrTypeNamed>(operandType)) {
        if (std::optional<std::string> operName = unaryOverloadName(expr.op)) {
            if (std::optional<std::string> mangled = table.lookupUnaryOperator(n->name, *operName)) {
                mangled = typedOperator(*n, *mangled);
                const FunctionSymbol* f = table.lookupFunction(*mangled);
                if (!f) failWith(FailureKind::NullPointer, "");
                std::vector<IrExpr> args{operand};
                for (const IrExpr& d : operatorDescriptorArgs(*n, *mangled, expr.operand, expr.line)) args.push_back(d);
                return call(*mangled, std::move(args), instantiateMember(arena, table, *n, *f).returnType);
            }
        }
    }
    IrUnaryOp op;
    switch (expr.op) {
        case TokenType::PLUS: return operand;
        case TokenType::MINUS: op = IrUnaryOp::NEG; break;
        case TokenType::BANG: op = IrUnaryOp::NOT; break;
        case TokenType::TILDE: op = IrUnaryOp::BIT_NOT; break;
        default: fail(std::string("Unknown unary op: ") + tokenTypeName(expr.op));
    }
    return make(arena, IrExprUnary{op, operand, operandType});
}

IrExpr IrGenerator::lowerIncDec(const ExprIncDec& expr) {
    IrExpr target = lowerExpr(expr.target);
    IrExprVar* variable = as<IrExprVar>(target);
    if (!variable) fail("increment expression target must lower to a variable");
    return make(arena, IrExprIncDec{variable, expr.op == TokenType::PLUS_PLUS ? 1 : -1, expr.prefix});
}

IrExpr IrGenerator::lowerBinary(const ExprBinary& expr) {
    // `.(args) * count` - `count` values built the same way, not a product.
    if (std::optional<std::pair<Expr, Expr>> repeated = asRepeatedConstruction(expr)) {
        if (IrExpr built = lowerRepeatedConstruction(repeated->first, repeated->second)) return built;
    }
    auto descriptorFor = [&](const std::string& param) -> IrExpr {
        const IrExpr* source = witnessSources.get(param);
        if (!source) failWith(FailureKind::NoSuchElement, "Key " + param + " is missing in the map.");
        return *source;
    };
    auto bounded = [&](const std::string& param, const char* need) {
        const OrderedSet<std::string>* b = witnessBounds.get(param);
        return b && b->contains(need);
    };
    // An integer literal beside a value of a type parameter bounded by `Number` is read at that type.
    auto operandOf = [&](const Expr& side, const std::string& param) -> IrExpr {
        TypeRefNamed ref;
        ref.name = param;
        if (IrExpr literal = numberLiteralAs(side, make(arena, std::move(ref)))) return literal;
        return lowerExpr(side);
    };
    // Two values of a type parameter bounded by `Equal` compare as the concrete type its descriptor names.
    if (expr.op == TokenType::EQUAL_EQUAL || expr.op == TokenType::BANG_EQUAL) {
        std::optional<std::string> param = witnessParamOf(expr.left);
        if (!param) param = witnessParamOf(expr.right);
        if (param && bounded(*param, Witnesses::EQUAL)) {
            IrExpr source = descriptorFor(*param);
            IrExpr l = operandOf(expr.left, *param);
            IrExpr r = operandOf(expr.right, *param);
            IrExpr equal = witnessCall("__witness_equal", {source, l, r}, IrTypes::boolean());
            if (expr.op == TokenType::EQUAL_EQUAL) return equal;
            return make(arena, IrExprUnary{IrUnaryOp::NOT, equal, IrTypes::boolean()});
        }
    }
    // Values of a type parameter bounded by `Order` order as the concrete type does.
    std::optional<IrBinaryOp> ordering;
    switch (expr.op) {
        case TokenType::LESS: ordering = IrBinaryOp::LT; break;
        case TokenType::LESS_EQUAL: ordering = IrBinaryOp::LTE; break;
        case TokenType::GREATER: ordering = IrBinaryOp::GT; break;
        case TokenType::GREATER_EQUAL: ordering = IrBinaryOp::GTE; break;
        default: break;
    }
    if (ordering) {
        std::optional<std::string> param = witnessParamOf(expr.left);
        if (!param) param = witnessParamOf(expr.right);
        if (param && bounded(*param, Witnesses::ORDER)) {
            IrExpr source = descriptorFor(*param);
            IrExpr l = operandOf(expr.left, *param);
            IrExpr r = operandOf(expr.right, *param);
            IrExpr compare = witnessCall("__witness_compare", {source, l, r}, IrTypes::intType());
            return make(arena, IrExprBinary{compare, *ordering, make(arena, IrExprIntLiteral{0}), IrTypes::boolean()});
        }
        // A partial order answers 2 for "unordered" (a NaN), which none of the four relations holds for.
        if (param && bounded(*param, Witnesses::PARTIAL_ORDER)) {
            IrExpr source = descriptorFor(*param);
            IrExpr l = operandOf(expr.left, *param);
            IrExpr r = operandOf(expr.right, *param);
            IrExpr compare = witnessCall("__witness_partial_compare", {source, l, r}, IrTypes::intType());
            auto holds = [&](IrBinaryOp op, int64_t value) -> IrExpr {
                return make(arena, IrExprBinary{compare, op, make(arena, IrExprIntLiteral{value}), IrTypes::boolean()});
            };
            switch (*ordering) {
                case IrBinaryOp::LT: return holds(IrBinaryOp::EQ, -1);
                case IrBinaryOp::LTE: return holds(IrBinaryOp::LTE, 0);
                case IrBinaryOp::GT: return holds(IrBinaryOp::EQ, 1);
                default: {
                    IrExpr atLeast = holds(IrBinaryOp::GTE, 0);
                    IrExpr ordered = holds(IrBinaryOp::LT, 2);
                    return make(arena, IrExprBinary{atLeast, IrBinaryOp::AND, ordered, IrTypes::boolean()});
                }
            }
        }
    }
    // Values of a type parameter bounded by `Number` compute as the concrete type
    // its descriptor names: with each other, or with an integer literal read at that type.
    const char* computed = nullptr;
    switch (expr.op) {
        case TokenType::PLUS: computed = "__witness_add"; break;
        case TokenType::MINUS: computed = "__witness_subtract"; break;
        case TokenType::STAR: computed = "__witness_multiply"; break;
        case TokenType::SLASH: computed = "__witness_divide"; break;
        case TokenType::PERCENT: computed = "__witness_remainder"; break;
        default: break;
    }
    if (computed) {
        TypeRef held = declaredRefOf(expr.left);
        if (!numberParamNamed(held)) held = declaredRefOf(expr.right);
        if (numberParamNamed(held)) {
            std::string param = cast<TypeRefNamed>(stripRef(held)).name;
            if (readsAsNumber(expr.left, param) && readsAsNumber(expr.right, param)) {
                return witnessCall(computed, {descriptorFor(param), operandOf(expr.left, param), operandOf(expr.right, param)}, IrTypes::any());
            }
        }
    }
    IrExpr left = lowerExpr(expr.left);
    // `x != null && use(x)` - as the resolver typed it.
    std::optional<bool> outcome = OptionalNarrowing::rightOperandOutcome(expr);
    IrExpr right = !outcome ? lowerExpr(expr.right) : narrowing(expr.left, *outcome, [&] { return lowerExpr(expr.right); });
    IrType leftType = typeOf(left);
    IrType rightType = typeOf(right);
    // Two values of any other type parameter compare as the concrete type its drop descriptor names.
    if (expr.op == TokenType::EQUAL_EQUAL || expr.op == TokenType::BANG_EQUAL) {
        if (IrExpr equal = describedEqual(expr.left, expr.right, left, right)) {
            if (expr.op == TokenType::EQUAL_EQUAL) return equal;
            return make(arena, IrExprUnary{IrUnaryOp::NOT, equal, IrTypes::boolean()});
        }
    }
    // Two values of a variant enum compare by their cases and payloads, and two optional values by what they hold.
    if (expr.op == TokenType::EQUAL_EQUAL || expr.op == TokenType::BANG_EQUAL) {
        if (IrExpr equal = valueEqual(left, right)) {
            if (expr.op == TokenType::EQUAL_EQUAL) return equal;
            return make(arena, IrExprUnary{IrUnaryOp::NOT, equal, IrTypes::boolean()});
        }
    }
    // Lane-wise arithmetic on SIMD vectors.
    if (irIs<IrTypeVector>(leftType) || irIs<IrTypeVector>(rightType)) return lowerVectorBinary(expr.op, left, right);
    // A tuple or an array compares part by part, by each part's own `==`.
    if ((expr.op == TokenType::EQUAL_EQUAL || expr.op == TokenType::BANG_EQUAL) && isStructural(leftType) && isStructural(rightType)) {
        IrExpr equal = structuralCall(StructuralKind::EQUAL, leftType, {left, right}, IrTypes::boolean());
        if (expr.op == TokenType::EQUAL_EQUAL) return equal;
        return make(arena, IrExprUnary{IrUnaryOp::NOT, equal, IrTypes::boolean()});
    }
    // Pointer arithmetic: ptr + n, ptr - n, ptr - ptr.
    if (irIs<IrTypePointer>(leftType) && IrTypes::isInteger(rightType) && (expr.op == TokenType::PLUS || expr.op == TokenType::MINUS)) {
        return call(expr.op == TokenType::PLUS ? "__ptrAdd" : "__ptrSub", {left, right}, leftType);
    }
    if (IrTypes::isInteger(leftType) && irIs<IrTypePointer>(rightType) && expr.op == TokenType::PLUS) return call("__ptrAdd", {right, left}, rightType);
    if (irIs<IrTypePointer>(leftType) && irIs<IrTypePointer>(rightType) && expr.op == TokenType::MINUS) return call("__ptrDiff", {left, right}, IrTypes::intType());
    // A primitive left operand may still have a declared operator, but only one that names its operand.
    if (!irIs<IrTypeNamed>(leftType) && IrTypes::isNumeric(leftType)) {
        if (std::optional<std::string> operName = operOverloadName(expr.op)) {
            std::optional<std::string> key = operandKeyOf(rightType);
            if (key && *key != toString(leftType)) {
                if (std::optional<std::string> mangled = table.lookupMethod(toString(leftType), *operName + "@" + *key)) {
                    // A `bridge` operator registers its name and no function: the backend's arithmetic answers.
                    if (const FunctionSymbol* func = table.lookupFunction(*mangled)) return call(*mangled, {left, right}, func->returnType);
                }
                // `2.0 * v`: the literal is read at the primitive that declares the operator.
                if (std::optional<LiteralOperand> literal = literalOperandOf(expr.left)) {
                    if (auto receiverOperator = table.lookupLiteralReceiverOperator(*operName, *key, *literal)) {
                        if (const FunctionSymbol* func = table.lookupFunction(receiverOperator->second)) {
                            IrExpr receiver = coerceToFloat(left, IrTypes::fromName(receiverOperator->first));
                            return call(receiverOperator->second, {receiver, right}, func->returnType);
                        }
                    }
                }
            }
        }
    }
    // Operator overloading on user types.
    if (const IrTypeNamed* lt = irAs<IrTypeNamed>(leftType)) {
        // A declared operator wins; otherwise the comparison family rewrites.
        if (std::optional<ComparisonPlan> plan = comparisonPlan(expr.op, lt->name, operandKeyOf(rightType), table, literalOperandOf(expr.right))) {
            plan->mangled = typedOperator(*lt, plan->mangled);
            switch (plan->kind) {
                case ComparisonPlan::Kind::Direct: {
                    const FunctionSymbol* func = table.lookupFunction(plan->mangled);
                    if (!func) failWith(FailureKind::NullPointer, "");
                    std::vector<IrExpr> args{left, operandAt(right, *lt, *func)};
                    for (const IrExpr& d : operatorDescriptorArgs(*lt, plan->mangled, expr.left, expr.line)) args.push_back(d);
                    return call(plan->mangled, std::move(args), instantiateMember(arena, table, *lt, *func).returnType);
                }
                // `a < b` -> `(a <=> b).isLess`, reached as a direct call on the enum the result names.
                case ComparisonPlan::Kind::Spaceship: {
                    const FunctionSymbol* cmp = table.lookupFunction(plan->mangled);
                    if (!cmp) failWith(FailureKind::NullPointer, "");
                    std::vector<IrExpr> args{left, right};
                    for (const IrExpr& d : operatorDescriptorArgs(*lt, plan->mangled, expr.left, expr.line)) args.push_back(d);
                    IrExpr threeWay = call(plan->mangled, std::move(args), cmp->returnType);
                    std::optional<std::string> predicate;
                    if (const IrTypeNamed* result = irAs<IrTypeNamed>(cmp->returnType)) predicate = table.lookupMethod(result->name, plan->predicate);
                    if (predicate) return call(*predicate, {threeWay}, IrTypes::boolean());
                    return make(arena, IrExprMethodCall{threeWay, plan->predicate, {}, IrTypes::boolean()});
                }
                case ComparisonPlan::Kind::NegatedEquals: {
                    const FunctionSymbol* func = table.lookupFunction(plan->mangled);
                    if (!func) failWith(FailureKind::NullPointer, "");
                    std::vector<IrExpr> args{left, right};
                    for (const IrExpr& d : operatorDescriptorArgs(*lt, plan->mangled, expr.left, expr.line)) args.push_back(d);
                    return make(arena, IrExprUnary{IrUnaryOp::NOT, call(plan->mangled, std::move(args), func->returnType), IrTypes::boolean()});
                }
            }
        }
        // Legacy same-type named-method overloads.
        if (irEquals(leftType, rightType)) {
            if (std::optional<std::string> methodName = operatorMethodName(expr.op)) {
                if (std::optional<std::string> mangled = table.lookupMethod(lt->name, *methodName)) {
                    const FunctionSymbol* func = table.lookupFunction(*mangled);
                    if (!func) failWith(FailureKind::NullPointer, "");
                    return call(*mangled, {left, right}, func->returnType);
                }
            }
            if (expr.op == TokenType::BANG_EQUAL) {
                if (std::optional<std::string> eqMangled = table.lookupMethod(lt->name, "equals")) {
                    const FunctionSymbol* func = table.lookupFunction(*eqMangled);
                    if (!func) failWith(FailureKind::NullPointer, "");
                    return make(arena, IrExprUnary{IrUnaryOp::NOT, call(*eqMangled, {left, right}, func->returnType), IrTypes::boolean()});
                }
            }
        }
    }
    // `a <=> b` on a built-in: the two tests a hand-written comparison makes; a float needs the third.
    if (expr.op == TokenType::SPACESHIP) {
        bool partial = IrTypes::isFloat(leftType) || IrTypes::isFloat(rightType) || irIs<IrTypeAny>(leftType) || irIs<IrTypeAny>(rightType);
        std::string enumName = partial ? "PartialCompare" : "Compare";
        IrType resultType = named(enumName);
        IrExpr less = make(arena, IrExprBinary{left, IrBinaryOp::LT, right, IrTypes::boolean()});
        IrExpr greater = make(arena, IrExprBinary{left, IrBinaryOp::GT, right, IrTypes::boolean()});
        IrExpr equal = make(arena, IrExprBinary{left, IrBinaryOp::EQ, right, IrTypes::boolean()});
        IrExpr tail = partial ? IrExpr(make(arena, IrExprIfExpr{equal, irEnumLiteral(arena, enumName, "Equal"), irEnumLiteral(arena, enumName, "Unordered"),
                                                                 resultType}))
                              : IrExpr(irEnumLiteral(arena, enumName, "Equal"));
        return make(arena, IrExprIfExpr{less, irEnumLiteral(arena, enumName, "Less"),
                                        make(arena, IrExprIfExpr{greater, irEnumLiteral(arena, enumName, "Greater"), tail, resultType}), resultType});
    }
    IrBinaryOp op = lowerBinaryOp(expr.op);
    // `small - 2` with `small: Byte` is a `Byte`: an unsuffixed integer literal is read at the other operand's width.
    const IrTypeInteger* li = irAs<IrTypeInteger>(leftType);
    const IrTypeInteger* ri = irAs<IrTypeInteger>(rightType);
    if (li && ri && !irEquals(leftType, rightType)) {
        if (isUntypedIntegerLiteral(expr.right)) {
            if (IrExpr at = integerConstantAt(right, leftType)) right = at;
        } else if (isUntypedIntegerLiteral(expr.left)) {
            if (IrExpr at = integerConstantAt(left, rightType)) left = at;
        }
    }
    IrType type;
    switch (op) {
        case IrBinaryOp::EQ:
        case IrBinaryOp::NEQ:
        case IrBinaryOp::LT:
        case IrBinaryOp::LTE:
        case IrBinaryOp::GT:
        case IrBinaryOp::GTE:
        case IrBinaryOp::AND:
        case IrBinaryOp::OR:
            type = IrTypes::boolean();
            break;
        // Arithmetic widens to the common numeric type; `*` also doubles as string repetition.
        case IrBinaryOp::ADD:
        case IrBinaryOp::SUB:
        case IrBinaryOp::MUL:
        case IrBinaryOp::DIV:
        case IrBinaryOp::MOD:
            type = irIs<IrTypeString>(typeOf(left)) || irIs<IrTypeString>(typeOf(right)) ? IrTypes::string() : numericResultType(typeOf(left), typeOf(right));
            break;
        default:
            type = typeOf(left);  // bitwise / shift - keep the left operand type
            break;
    }
    if (irIs<IrTypeString>(type)) {
        left = rendered(left);
        right = rendered(right);
    }
    bool arithmetic = op == IrBinaryOp::ADD || op == IrBinaryOp::SUB || op == IrBinaryOp::MUL || op == IrBinaryOp::DIV || op == IrBinaryOp::MOD;
    if (arithmetic && IrTypes::isFloat(type)) {
        // `Int * Double` is a `Double`: the integer is converted, and a float literal read at the promoted type.
        left = promotedOperand(left, type);
        right = promotedOperand(right, type);
    } else {
        left = coerceToFloat(left, typeOf(right));
        right = coerceToFloat(right, typeOf(left));
    }
    return make(arena, IrExprBinary{left, op, right, type});
}

}  // namespace azora
