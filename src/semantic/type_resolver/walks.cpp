// TypeResolver: : range values and
// `for` walks (RANGE_DIP §4, §6), members a bound declares, where clauses
// that mention a parameter, hash refusal, operator names, `when` variants.
#include "semantic/type_resolver.h"

#include "base/collections.h"
#include "base/failure.h"
#include "base/text.h"
#include "ir/mangling.h"
#include "semantic/member_types.h"
#include "semantic/step_text.h"

namespace azora {

namespace {

const char* const HASHED = "__hashed";
const char* const ORDER = "Order";
const char* const PARTIAL_ORDER = "PartialOrder";

}  // namespace

IrType TypeResolver::resolveRangeValue(const Expr& whole) {
    const ExprRange& expr = cast<ExprRange>(whole);
    IrType fromOwn = resolveExpr(expr.from);
    if (!fromOwn) return IrType{};
    IrType toOwn = resolveExpr(expr.to);
    if (!toOwn) return IrType{};
    IrType from = adoptLiteralType(expr.from, fromOwn, toOwn);
    IrType to = adoptLiteralType(expr.to, toOwn, from);
    if (!irEquals(from, to) && !isErased(from) && !isErased(to)) {
        errors.push_back("line " + str(expr.line) + ": range bounds must have one type, got " + shown(from) + " and " + shown(to) +
                         "; convert one, as in 'a as " + shown(to) + "'");
        return IrType{};
    }
    IrType bound = isErased(from) ? to : from;
    TypeRef ref;
    if (isErased(bound)) {
        // A type parameter of the code doing the asking: only as good as its
        // declared bounds, as anything handed a bounded parameter is.
        TypeRef written = declaredRefOf(expr.from);
        if (!written) written = declaredRefOf(expr.to);
        const TypeRefNamed* declared = as<TypeRefNamed>(unborrowed(written));
        if (declared && !(declared->args.empty() && currentFuncTypeParams.contains(declared->name))) declared = nullptr;
        if (!declared) {
            errors.push_back("line " + str(expr.line) +
                             ": cannot tell which type the bounds of this range are; give them a declared type, as in 'fin a: Int = …'");
            return IrType{};
        }
        const Bounds::BoundSet* has = currentTypeParamBounds.get(declared->name);
        static const std::vector<Bounds::Bound> none;
        const std::vector<Bounds::Bound>& items = has ? has->items : none;
        if (!Bounds::includes(arena, items, Bounds::Bound{PARTIAL_ORDER, {}}, nullptr) &&
            !Bounds::includes(arena, items, Bounds::Bound{ORDER, {}}, nullptr)) {
            errors.push_back("line " + str(expr.line) + ": a range of '" + declared->name + "' needs an order, and '" + declared->name +
                             "' is not declared to have one; add 'where " + declared->name + ": PartialOrder'");
            return IrType{};
        }
        ref = unborrowed(written);
    } else {
        if (!isOrdered(bound)) {
            errors.push_back("line " + str(expr.line) + ": '" + shown(bound) +
                             "' has no order, so 'a..b' cannot be a range of it; a range needs 'PartialOrder'");
            return IrType{};
        }
        ref = typeRefOf(arena, bound);
    }
    table.defineRangeBounds(whole, ref);
    return make(arena, IrTypeNamed{Intrinsics::RANGE, {bound}});
}

IrType TypeResolver::boundMemberType(const ExprMethodCall& expr) {
    std::optional<std::string> param = typeParamOf(expr.target);
    if (!param) return IrType{};
    const SpecMethodSig* sig = nullptr;
    if (const Bounds::BoundSet* bounds = currentTypeParamBounds.get(*param)) {
        for (const Bounds::Bound& bound : bounds->items) {
            sig = table.lookupSpecMethod(bound.spec, expr.name);
            if (sig) break;
        }
    }
    if (!sig) return IrType{};
    if (sig->isProperty || sig->paramTypes.size() != expr.args.size()) return IrType{};
    std::function<IrType(const IrType&)> erased = [&](const IrType& type) -> IrType {
        const IrTypeNamed* named = irAs<IrTypeNamed>(type);
        if (named && named->name == "Self") return IrTypes::any();
        if (const IrTypeNullable* nullable = irAs<IrTypeNullable>(type)) return make(arena, IrTypeNullable{erased(nullable->inner)});
        return type;
    };
    for (size_t i = 0; i < expr.args.size(); i++) {
        IrType expected = erased(sig->paramTypes[i]);
        if (!(isErased(expected) ? resolveExpr(expr.args[i]) : resolveContextualArgument(expr.args[i], expected))) return IrType{};
    }
    // Which implementer answers is known where the type parameter is: in the copy made for the call's types. The
    // compiler's own capabilities have a dispatcher that generic code calls as it is.
    if (sig->owner != "Equal" && sig->owner != "Hash" && sig->owner != "Clone") noteComputed();
    return erased(sig->returnType);
}

IrType TypeResolver::resolveWalk(const StmtFor& stmt, const Expr& rangeExpr) {
    const ExprRange& range = cast<ExprRange>(rangeExpr);
    IrType declared;
    if (stmt.declaredType) {
        try {
            declared = IrTypes::resolve(arena, stmt.declaredType, currentFuncTypeParams);
        } catch (const CompileFailure&) {
            declared = IrType{};
        }
    }
    IrType fromOwn = resolveExpr(range.from);
    if (!fromOwn) return IrType{};
    IrType toOwn = resolveExpr(range.to);
    if (!toOwn) return IrType{};
    IrType from = adoptLiteralType(range.from, fromOwn, declared ? declared : toOwn);
    IrType to = adoptLiteralType(range.to, toOwn, declared ? declared : from);
    if (!irEquals(from, to) && !isErased(from) && !isErased(to)) {
        errors.push_back("line " + str(stmt.line) + ": range bounds must have one type, got " + shown(from) + " and " + shown(to) +
                         "; convert one, as in 'a as " + shown(to) + "'");
        return IrType{};
    }
    IrType row = isErased(from) ? to : from;
    if (isErased(row)) {
        // Generic code: both bounds of one type parameter.
        std::optional<std::string> fromParam = typeParamOf(range.from);
        std::optional<std::string> toParam = typeParamOf(range.to);
        std::optional<std::string> param = fromParam ? fromParam : toParam;
        if (!param || fromParam != param || toParam != param) {
            errors.push_back("line " + str(stmt.line) +
                             ": cannot tell which type this range's bounds are; give them a declared type, as in 'fin a: Int = …'");
            return IrType{};
        }
        std::optional<TypeRef> stride = walkStride(stmt, row, param);
        if (!stride) return IrType{};
        table.defineRangeBounds(rangeExpr, make(arena, TypeRefNamed{*param}));
        if (*stride) table.defineWalkStride(rangeExpr, *stride);
        return row;
    }
    std::optional<TypeRef> stride = walkStride(stmt, row, std::nullopt);
    if (!stride) return IrType{};
    table.defineRangeBounds(rangeExpr, typeRefOf(arena, row));
    if (*stride) table.defineWalkStride(rangeExpr, *stride);
    return row;
}

/** A walk's stride: none when the walk cannot step; a null ref when generic code steps by an unknown `S`'s unit. */
std::optional<TypeRef> TypeResolver::walkStride(const StmtFor& stmt, const IrType& row, const std::optional<std::string>& param) {
    std::string shownRow = param ? *param : shown(row);
    IrType stride;
    if (param) {
        const Bounds::Bound* bound = nullptr;
        if (const Bounds::BoundSet* bounds = currentTypeParamBounds.get(*param)) {
            for (const Bounds::Bound& b : bounds->items) {
                if (substringAfterLast(b.spec, "__") == Intrinsics::STEP) {
                    bound = &b;
                    break;
                }
            }
        }
        if (!bound) {
            errors.push_back("line " + str(stmt.line) + ": cannot walk a 'Range<" + *param + ">': '" + *param +
                             "' is not bounded by 'Step'; write 'where " + *param + ": Step'");
            return std::nullopt;
        }
        if (!bound->args.empty()) {
            try {
                stride = IrTypes::resolve(arena, bound->args.front(), currentFuncTypeParams);
            } catch (const CompileFailure&) {
                stride = IrType{};
            }
        }
    } else {
        // An `Int` range is the language's own counter loop, which needs no
        // declaration - it walks with or without std loaded.
        stride = irEquals(row, IrTypes::intType()) ? IrTypes::intType() : strideOfType(row);
        if (!stride) {
            errors.push_back("line " + str(stmt.line) + ": cannot walk a 'Range<" + shownRow + ">': '" + shownRow + "' does not implement 'Step'");
            return std::nullopt;
        }
    }
    if (!stmt.step) return stride ? typeRefOf(arena, stride) : TypeRef{};
    const Expr& step = stmt.step;
    IrType written = resolveExpr(step);
    if (!written) return std::nullopt;
    if (!stride) {
        // `T: Step` says T steps, not by what: a written step cannot be checked.
        IrType stepType = adoptLiteralType(step, written, written);
        std::string p = param ? *param : "null";
        errors.push_back("line " + str(stmt.line) + ": 'by " + stepText(step) + "' is a " + shown(stepType) + ", but '" + p +
                         ": Step' does not say what '" + p + "' steps by; write 'where " + p + ": Step<" + shown(stepType) + ">'");
        return std::nullopt;
    }
    IrType stepType = adoptLiteralType(step, written, stride);
    if (!irEquals(stepType, stride)) {
        errors.push_back("line " + str(stmt.line) + ": 'by " + stepText(step) + "' is a " + shown(stepType) + ", but a 'Range<" + shownRow +
                         ">' steps by " + shown(stride));
        return std::nullopt;
    }
    return typeRefOf(arena, stride);
}

std::optional<std::string> TypeResolver::typeParamOf(const Expr& expr) {
    const TypeRefNamed* named = as<TypeRefNamed>(unborrowed(declaredRefOf(expr)));
    if (named && named->args.empty() && currentFuncTypeParams.contains(named->name)) return named->name;
    return std::nullopt;
}

std::optional<std::pair<IrType, std::optional<std::string>>> TypeResolver::resolveRangeValueWalk(const StmtFor& stmt, const IrType& bound) {
    std::optional<std::string> param;
    if (isErased(bound)) {
        const TypeRefNamed* declared = as<TypeRefNamed>(unborrowed(declaredRefOf(stmt.iterable)));
        const TypeRefNamed* argument = declared && declared->args.size() == 1 ? as<TypeRefNamed>(declared->args[0]) : nullptr;
        if (argument && argument->args.empty() && currentFuncTypeParams.contains(argument->name)) param = argument->name;
        if (!param) {
            errors.push_back("line " + str(stmt.line) +
                             ": cannot tell which type this range's bounds are; give it a declared type, as in 'fin r: Range<Int> = …'");
            return std::nullopt;
        }
    }
    std::optional<TypeRef> stride = walkStride(stmt, bound, param);
    if (!stride) return std::nullopt;
    table.defineRangeBounds(stmt.iterable, param ? TypeRef(make(arena, TypeRefNamed{*param})) : typeRefOf(arena, bound));
    if (*stride) table.defineWalkStride(stmt.iterable, *stride);
    return std::make_pair(bound, param);
}

IrType TypeResolver::strideOfType(const IrType& type) {
    const IrTypeNamed* named = irAs<IrTypeNamed>(type);
    std::string name = named ? named->name : toString(type);
    for (const TraitConformance& conformance : table.allConformances()) {
        if (conformance.typeName != name || substringAfterLast(conformance.contractName, "__") != Intrinsics::STEP) continue;
        if (!conformance.typeArgs.empty()) {
            try {
                if (IrType stride = IrTypes::resolve(arena, conformance.typeArgs.front())) return stride;
            } catch (const CompileFailure&) {
            }
        }
        return type;
    }
    return IrType{};
}

bool TypeResolver::isOrdered(const IrType& type) {
    if (IrTypes::isNumeric(type) || irIs<IrTypeChar>(type) || irIs<IrTypeBool>(type) || irIs<IrTypeString>(type)) return true;
    if (const IrTypeNamed* named = irAs<IrTypeNamed>(type)) {
        for (const TraitConformance& conformance : table.allConformances()) {
            if (conformance.typeName == named->name && substringAfterLast(conformance.contractName, "__") == PARTIAL_ORDER) return true;
        }
    }
    return false;
}

bool TypeResolver::clauseMentions(const Expr& clause, const std::string& param) {
    switch (clause.kind()) {
        case ExprKind::Identifier: return cast<ExprIdentifier>(clause).name == param;
        case ExprKind::Grouping: return clauseMentions(cast<ExprGrouping>(clause).expr, param);
        case ExprKind::Binary: {
            const ExprBinary& binary = cast<ExprBinary>(clause);
            return clauseMentions(binary.left, param) || clauseMentions(binary.right, param);
        }
        case ExprKind::Unary: return clauseMentions(cast<ExprUnary>(clause).operand, param);
        case ExprKind::IsCheck: return clauseMentions(cast<ExprIsCheck>(clause).expr, param);
        case ExprKind::InCheck: {
            const ExprInCheck& check = cast<ExprInCheck>(clause);
            return clauseMentions(check.value, param) || clauseMentions(check.collection, param);
        }
        case ExprKind::Member: return clauseMentions(cast<ExprMember>(clause).target, param);
        case ExprKind::Range: {
            const ExprRange& range = cast<ExprRange>(clause);
            return clauseMentions(range.from, param) || clauseMentions(range.to, param);
        }
        case ExprKind::Spread: return clauseMentions(cast<ExprSpread>(clause).array, param);
        default: return false;
    }
}

OrderedSet<std::string> TypeResolver::concretelyBound(const std::vector<std::string>& typeParams, const Bindings& bindings) {
    OrderedSet<std::string> out;
    for (const std::string& param : typeParams) {
        const std::vector<TypeRef>* bound = bindings.get(param);
        if (bound && bound->size() == 1 && concreteConstraintBinding(bound->front())) out.add(param);
    }
    return out;
}

std::optional<std::string> TypeResolver::incomparablePart(const IrType& type) {
    switch (type.kind()) {
        case IrTypeKind::Tuple:
            for (const IrType& element : irCast<IrTypeTuple>(type).elements) {
                if (std::optional<std::string> part = incomparablePart(element)) return part;
            }
            return std::nullopt;
        case IrTypeKind::Array: return incomparablePart(irCast<IrTypeArray>(type).element);
        case IrTypeKind::Nullable: return incomparablePart(irCast<IrTypeNullable>(type).inner);
        case IrTypeKind::Named: {
            const std::string& name = irCast<IrTypeNamed>(type).name;
            if (comparesEqual(name)) return std::nullopt;
            return name;
        }
        default: return std::nullopt;
    }
}

std::optional<std::string> TypeResolver::hashRefusal(const IrType& type) {
    if (!table.lookupSpec("Hash")) return std::nullopt;
    std::optional<ConstraintEvaluator::Binding> binding = ConstraintEvaluator::bindingOf(arena, typeRefOf(arena, type));
    if (!binding) return std::nullopt;
    ExprIsCheck check;
    check.expr = make(arena, ExprIdentifier{HASHED, 0});
    check.typeName = "Hash";
    check.line = 0;
    ConstraintEvaluator::Bindings bindings;
    bindings.set(HASHED, *binding);
    ConstraintEvaluator::Outcome outcome = ConstraintEvaluator::evaluate(arena, make(arena, std::move(check)), bindings, &table, assumedTypeParams());
    if (outcome.kind != ConstraintEvaluator::Outcome::Kind::Violated) return std::nullopt;
    return substringAfter(outcome.text, ": ");
}

std::optional<std::string> TypeResolver::operatorMethodName(TokenType op) {
    switch (op) {
        case TokenType::PLUS: return "plus";
        case TokenType::MINUS: return "minus";
        case TokenType::STAR: return "times";
        case TokenType::SLASH: return "div";
        case TokenType::PERCENT: return "mod";
        case TokenType::EQUAL_EQUAL: return "equals";
        default: return std::nullopt;
    }
}

std::optional<std::string> TypeResolver::operOverloadName(TokenType op) {
    switch (op) {
        case TokenType::PLUS: return "oper+";
        case TokenType::MINUS: return "oper-";
        case TokenType::STAR: return "oper*";
        case TokenType::SLASH: return "oper/";
        case TokenType::PERCENT: return "oper%";
        case TokenType::EQUAL_EQUAL: return "oper==";
        case TokenType::BANG_EQUAL: return "oper!=";
        case TokenType::LESS: return "oper<";
        case TokenType::LESS_EQUAL: return "oper<=";
        case TokenType::GREATER: return "oper>";
        case TokenType::GREATER_EQUAL: return "oper>=";
        case TokenType::TILDE: return "oper~";
        default: return std::nullopt;
    }
}

std::optional<std::string> TypeResolver::extractVariantName(const Expr& pattern, const SymbolTable& /*table*/) {
    switch (pattern.kind()) {
        case ExprKind::Member: return cast<ExprMember>(pattern).name;
        case ExprKind::MethodCall: return cast<ExprMethodCall>(pattern).name;
        // `.Red` names the same variant `Color.Red` does; leaving it out here
        // would call an exhaustive `when` non-exhaustive for having written its
        // patterns the short way.
        case ExprKind::InferredMember: return cast<ExprInferredMember>(pattern).name;
        case ExprKind::StringLiteral: return cast<ExprStringLiteral>(pattern).value;
        default: return std::nullopt;
    }
}

}  // namespace azora
