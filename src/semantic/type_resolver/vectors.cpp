// TypeResolver: the SIMD vectors of std.simd (`Float4`, `Int8`, …) - how one
// is built, its lane-wise operators, and its lanes. The members std.simd
// declares (`sum`, `min`, `dot`, the masks) are typed from those declarations
// like any primitive's.
#include "semantic/type_resolver.h"

#include "base/text.h"

namespace azora {

namespace {

/** Whether [type] is a vector with integer lanes. */
bool hasIntegerLanes(const IrType& type) {
    const IrTypeVector* vector = irAs<IrTypeVector>(type);
    return vector && IrTypes::isInteger(vector->element);
}

}  // namespace

IrType TypeResolver::laneOrSelf(const IrType& type) {
    const IrTypeVector* vector = irAs<IrTypeVector>(type);
    return vector ? vector->element : type;
}

IrType TypeResolver::vectorCallee(const ExprCall& expr) {
    if (expr.receiver || !expr.typeArgs.empty()) return IrType{};
    // The name may be an alias of a shape.
    const TypeRef* alias = IrTypes::aliases().get(expr.callee);
    const TypeRefNamed* named = alias ? as<TypeRefNamed>(*alias) : nullptr;
    const std::string& name = named ? named->name : expr.callee;
    IrType vector = IrTypes::vectorNamed(name);
    // Only where std.simd declares it: an import is what makes the name mean the vector.
    if (!vector || !table.lookupStruct(name)) return IrType{};
    return vector;
}

IrType TypeResolver::resolveVectorConstruction(const ExprCall& expr, const IrType& vector) {
    const IrTypeVector& shape = irCast<IrTypeVector>(vector);
    std::string name = shape.name;
    auto lane = [&](const Expr& argument, size_t position) {
        IrType resolved = resolveContextualArgument(argument, shape.element);
        if (!resolved) return false;
        IrType at = adoptLiteralType(argument, resolved, shape.element);
        if (!irEquals(at, shape.element)) {
            errors.push_back("line " + str(expr.line) + ": lane " + str((long long)position) + " of '" + name + "' is a " + shown(shape.element) +
                             ", got " + shown(at));
            return false;
        }
        return true;
    };
    // `Float4(values, at)` - consecutive elements of an array.
    if (expr.args.size() == 2 && shape.lanes != 2) {
        IrType values = resolveExpr(expr.args[0]);
        if (!values) return IrType{};
        const IrTypeArray* array = irAs<IrTypeArray>(values);
        if (!array || !irEquals(array->element, shape.element)) {
            errors.push_back("line " + str(expr.line) + ": '" + name + "' is built from " + str((long long)shape.lanes) +
                             " lanes, one value for every lane, or an Array<" + shown(shape.element) + "> and an index; got " + shown(values) +
                             " first");
            return IrType{};
        }
        IrType at = resolveContextualArgument(expr.args[1], IrTypes::intType());
        if (!at) return IrType{};
        if (!irEquals(adoptLiteralType(expr.args[1], at, IrTypes::intType()), IrTypes::intType())) {
            errors.push_back("line " + str(expr.line) + ": the index '" + name + "' reads from is an Int, got " + shown(at));
            return IrType{};
        }
        return vector;
    }
    // `Double2(values, at)` has two arguments too: the first says which it is.
    if (expr.args.size() == 2) {
        IrType first = inferredTargetType(expr.args[0]);
        if (irIs<IrTypeArray>(first)) {
            IrType values = resolveExpr(expr.args[0]);
            const IrTypeArray* array = irAs<IrTypeArray>(values);
            if (!array || !irEquals(array->element, shape.element)) {
                errors.push_back("line " + str(expr.line) + ": '" + name + "' reads an Array<" + shown(shape.element) + ">, got " + shown(values));
                return IrType{};
            }
            IrType at = resolveContextualArgument(expr.args[1], IrTypes::intType());
            if (!at) return IrType{};
            if (!irEquals(adoptLiteralType(expr.args[1], at, IrTypes::intType()), IrTypes::intType())) {
                errors.push_back("line " + str(expr.line) + ": the index '" + name + "' reads from is an Int, got " + shown(at));
                return IrType{};
            }
            return vector;
        }
    }
    if (expr.args.size() != 1 && expr.args.size() != (size_t)shape.lanes) {
        errors.push_back("line " + str(expr.line) + ": '" + name + "' is built from " + str((long long)shape.lanes) +
                         " lanes, one value for every lane, or an Array<" + shown(shape.element) + "> and an index; got " +
                         str((long long)expr.args.size()) + " arguments");
        return IrType{};
    }
    for (size_t i = 0; i < expr.args.size(); i++) {
        if (is<ExprNamedArg>(expr.args[i])) {
            errors.push_back("line " + str(expr.line) + ": the lanes of '" + name + "' are given in order, without names");
            return IrType{};
        }
        if (!lane(expr.args[i], i)) return IrType{};
    }
    return vector;
}

IrType TypeResolver::resolveVectorBinary(TokenType op, const IrType& left, const IrType& right, int32_t line) {
    const IrTypeVector* lv = irAs<IrTypeVector>(left);
    const IrTypeVector* rv = irAs<IrTypeVector>(right);
    const IrTypeVector& shape = lv ? *lv : *rv;
    IrType vector = lv ? left : right;
    std::string opName = tokenTypeName(op);
    // The other operand is the same vector, or one lane's value standing for every lane.
    IrType other = lv ? right : left;
    bool sameShape = irEquals(left, right);
    if (!sameShape && !irEquals(other, shape.element)) {
        errors.push_back("line " + str(line) + ": cannot apply '" + opName + "' to " + shown(left) + " and " + shown(right) + " - a " + shape.name +
                         " operand is another " + shape.name + " or a " + shown(shape.element) + " standing for every lane");
        return IrType{};
    }
    bool integer = IrTypes::isInteger(shape.element);
    switch (op) {
        case TokenType::PLUS:
        case TokenType::MINUS:
        case TokenType::STAR:
            return vector;
        case TokenType::SLASH:
            if (integer) {
                errors.push_back("line " + str(line) + ": integer lanes have no vector division; divide the lanes one by one");
                return IrType{};
            }
            return vector;
        case TokenType::AMP:
        case TokenType::PIPE:
        case TokenType::CARET:
        case TokenType::SHIFT_LEFT:
        case TokenType::SHIFT_RIGHT:
        case TokenType::SHIFT_RIGHT_UNSIGNED:
            if (!integer) {
                errors.push_back("line " + str(line) + ": '" + opName + "' needs integer lanes, and " + shape.name + "'s are " + shown(shape.element));
                return IrType{};
            }
            // A shift's count is a lane value or a vector of them, never shifted itself.
            if (isShift(op) && !lv) {
                errors.push_back("line " + str(line) + ": '" + opName + "' shifts a vector; its count cannot be one");
                return IrType{};
            }
            return vector;
        case TokenType::EQUAL_EQUAL:
        case TokenType::BANG_EQUAL:
            if (!sameShape) {
                errors.push_back("line " + str(line) + ": cannot compare " + shown(left) + " and " + shown(right));
                return IrType{};
            }
            return IrTypes::boolean();
        case TokenType::LESS:
        case TokenType::LESS_EQUAL:
        case TokenType::GREATER:
        case TokenType::GREATER_EQUAL:
            errors.push_back("line " + str(line) + ": vectors are not ordered - '" + opName + "' compares lane by lane as '" +
                             (op == TokenType::LESS            ? "lessMask"
                              : op == TokenType::LESS_EQUAL    ? "lessOrEqualMask"
                              : op == TokenType::GREATER       ? "greaterMask"
                                                               : "greaterOrEqualMask") +
                             "(rhs)'");
            return IrType{};
        default:
            errors.push_back("line " + str(line) + ": cannot apply '" + opName + "' to " + shown(left) + " and " + shown(right));
            return IrType{};
    }
}

IrType TypeResolver::resolveVectorUnary(TokenType op, const IrType& operand, int32_t line) {
    const IrTypeVector& shape = irCast<IrTypeVector>(operand);
    switch (op) {
        case TokenType::MINUS: {
            const IrTypeInteger* integer = irAs<IrTypeInteger>(shape.element);
            if (integer && !integer->isSigned) {
                errors.push_back("line " + str(line) + ": cannot negate " + std::string(shape.name) + ", whose lanes are unsigned");
                return IrType{};
            }
            return operand;
        }
        case TokenType::PLUS: return operand;
        case TokenType::TILDE:
            if (!hasIntegerLanes(operand)) {
                errors.push_back("line " + str(line) + ": '~' needs integer lanes, and " + shape.name + "'s are " + shown(shape.element));
                return IrType{};
            }
            return operand;
        default:
            errors.push_back("line " + str(line) + ": cannot apply '" + tokenTypeName(op) + "' to " + shape.name);
            return IrType{};
    }
}

std::optional<int32_t> TypeResolver::vectorLaneNamed(const std::string& name) {
    if (name == "x") return 0;
    if (name == "y") return 1;
    if (name == "z") return 2;
    if (name == "w") return 3;
    return std::nullopt;
}

IrType TypeResolver::resolveVectorLane(const IrType& vector, int32_t lane, const std::string& spelled, int32_t line) {
    const IrTypeVector& shape = irCast<IrTypeVector>(vector);
    if (lane < 0 || lane >= shape.lanes) {
        errors.push_back("line " + str(line) + ": " + shape.name + " has lanes 0 to " + str((long long)shape.lanes - 1) + ", so '" + spelled +
                         "' is not one of them");
        return IrType{};
    }
    return shape.element;
}

IrType TypeResolver::resolveVectorIndex(const ExprIndex& expr, const IrType& vector) {
    IrType index = resolveContextualArgument(expr.index, IrTypes::intType());
    if (!index) return IrType{};
    if (!irEquals(adoptLiteralType(expr.index, index, IrTypes::intType()), IrTypes::intType())) {
        errors.push_back("line " + str(expr.line) + ": a lane index is an Int, got " + shown(index));
        return IrType{};
    }
    // A lane written as a number is checked here; any other is checked when it is read.
    if (const ExprIntLiteral* literal = as<ExprIntLiteral>(expr.index)) {
        return resolveVectorLane(vector, (int32_t)literal->value, str((long long)literal->value), expr.line);
    }
    return irCast<IrTypeVector>(vector).element;
}

void TypeResolver::resolveVectorLaneStore(const Expr& target, const IrType& vector, const Expr& index, std::optional<int32_t> lane, const Expr& value,
                                          int32_t line) {
    // The vector is replaced as a whole, so the place it is in has to be one a value can be stored back into.
    if (!is<ExprIdentifier>(target) && !is<ExprMember>(target) && !is<ExprIndex>(target)) {
        errors.push_back("line " + str(line) + ": a lane is written in a vector held in a variable, a field or an element");
        return;
    }
    const IrTypeVector& shape = irCast<IrTypeVector>(vector);
    if (lane) {
        if (!resolveVectorLane(vector, *lane, std::string(1, "xyzw"[*lane]), line)) return;
    } else {
        ExprIndex read;
        read.target = target;
        read.index = index;
        read.line = line;
        if (!resolveVectorIndex(read, vector)) return;
    }
    IrType valueType = resolveContextualArgument(value, shape.element);
    if (!valueType) return;
    IrType at = adoptLiteralType(value, valueType, shape.element);
    if (!irEquals(at, shape.element)) {
        errors.push_back("line " + str(line) + ": a lane of " + shape.name + " is a " + shown(shape.element) + ", got " + shown(at));
    }
}

}  // namespace azora
