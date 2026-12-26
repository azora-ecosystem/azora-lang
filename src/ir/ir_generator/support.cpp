// IrGenerator: type mentions, auto-deref, builtin method types,
// operator names, aliases, numeric literal widths and promotions, field values,
// inferred members, default arguments and literal constants.
#include "ir/ir_generator.h"

#include "base/collections.h"
#include "base/failure.h"
#include "base/text.h"
#include "frontend/token.h"
#include "ir/ir_rewriter.h"

namespace azora {
namespace {

/** Whether [value], decimal digits, is above [limit], more of them. */
bool above(const std::string& value, const std::string& limit) {
    return value.size() != limit.size() ? value.size() > limit.size() : value > limit;
}

/** The digits of [literal], whatever its type: a wide one's value keeps only its low bits. */
std::string digitsOf(const IrExprIntLiteral& literal) {
    bool decimal = literal.text && !literal.text->empty() && literal.text->find_first_not_of("0123456789") == std::string::npos;
    std::string digits = decimal ? *literal.text : std::to_string((uint64_t)literal.value);
    size_t first = digits.find_first_not_of('0');
    return first == std::string::npos ? "0" : digits.substr(first);
}

/** Whether [literal] is a number an `Int` does not hold; its negation may be one it does. */
bool exceedsInt(const IrExprIntLiteral& literal, bool negated = false) {
    if (literal.value < 0 && !literal.text) return literal.value < INT32_MIN;
    return above(digitsOf(literal), negated ? "2147483648" : "2147483647");
}

/** [expr], about to be converted: a literal wider than an `Int` is first read whole, not by its low bits (`fin d: Double = 5_000_000_000`). */
IrExpr heldWhole(Arena& arena, const IrExpr& expr) {
    const IrExprIntLiteral* literal = as<IrExprIntLiteral>(expr);
    if (!literal || !irEquals(literal->type, IrTypes::defaultInt()) || !exceedsInt(*literal)) return expr;
    std::string digits = digitsOf(*literal);
    IrExprIntLiteral whole = *literal;
    whole.type = above(digits, "18446744073709551615") ? IrTypes::ucent() : above(digits, "9223372036854775807") ? IrTypes::ulongType() : IrTypes::longType();
    return make(arena, std::move(whole));
}

}  // namespace

bool IrGenerator::typeRefMentionsAny(const TypeRef& ref, const OrderedSet<std::string>& names) {
    auto any = [&](const std::vector<TypeRef>& items) {
        for (const TypeRef& t : items) {
            if (typeRefMentionsAny(t, names)) return true;
        }
        return false;
    };
    switch (ref.kind()) {
        case TypeRefKind::None: return false;
        case TypeRefKind::Named: return names.contains(cast<TypeRefNamed>(ref).name) || any(cast<TypeRefNamed>(ref).args);
        case TypeRefKind::Array: return typeRefMentionsAny(cast<TypeRefArray>(ref).element, names);
        case TypeRefKind::Map: return typeRefMentionsAny(cast<TypeRefMap>(ref).key, names) || typeRefMentionsAny(cast<TypeRefMap>(ref).value, names);
        case TypeRefKind::Set: return typeRefMentionsAny(cast<TypeRefSet>(ref).element, names);
        case TypeRefKind::Function: {
            const TypeRefFunction& f = cast<TypeRefFunction>(ref);
            return any(f.params) || typeRefMentionsAny(f.ret, names) || any(f.receivers);
        }
        case TypeRefKind::Tuple: return any(cast<TypeRefTuple>(ref).elements);
        case TypeRefKind::Nullable: return typeRefMentionsAny(cast<TypeRefNullable>(ref).inner, names);
        case TypeRefKind::Pointer: return typeRefMentionsAny(cast<TypeRefPointer>(ref).inner, names);
        case TypeRefKind::Reference: return typeRefMentionsAny(cast<TypeRefReference>(ref).inner, names);
        case TypeRefKind::Failable: return typeRefMentionsAny(cast<TypeRefFailable>(ref).ok, names);
        case TypeRefKind::Const: return false;
    }
    return false;
}

/** Applies one user-defined `impl deref` when the wrapper lacks the member but its target has it. */
IrExpr IrGenerator::autoDerefMemberTarget(const IrExpr& target, const std::string& name, bool method) {
    const IrTypeNamed* wrapper = irAs<IrTypeNamed>(typeOf(target));
    if (!wrapper) return target;
    auto has = [&](const std::string& owner) {
        const StructType* st = table.lookupStruct(owner);
        const StructField* field = st ? st->field(name) : nullptr;
        if (method) return (bool)table.lookupMethod(owner, name) || (field && irIs<IrTypeFunction>(field->type));
        return field != nullptr || (bool)table.lookupMethod(owner, name);
    };
    if (has(wrapper->name)) return target;
    std::optional<std::string> derefName = table.lookupMethod(wrapper->name, "operDeref");
    if (!derefName) return target;
    const FunctionSymbol* deref = table.lookupFunction(*derefName);
    if (!deref) return target;
    const IrTypeNamed* inner = irAs<IrTypeNamed>(deref->returnType);
    if (!inner) return target;
    if (inner->name == wrapper->name) return target;
    if (has(inner->name)) return call(*derefName, {target}, deref->returnType);
    return target;
}

/** Resolves the return type of a builtin method on a receiver of [receiverType]. */
IrType IrGenerator::builtinMethodReturnType(const IrType& receiverType, const std::string& name) {
    // `Hash`'s member answers a ULong whatever the receiver is.
    if (name == "hash") return IrTypes::ulongType();
    if (const IrTypeArray* a = irAs<IrTypeArray>(receiverType)) {
        if (name == "add" || name == "insert" || name == "remove" || name == "clear") return IrTypes::unit();
        if (name == "removeAt" || name == "removeFirst" || name == "removeLast" || name == "pop") return a->element;
        if (name == "contains") return IrTypes::boolean();
        if (name == "indexOf") return IrTypes::intType();
        if (name == "fill") return receiverType;
        return IrTypes::any();
    }
    if (irIs<IrTypeSet>(receiverType)) {
        if (name == "add" || name == "remove" || name == "contains") return IrTypes::boolean();
        if (name == "clear") return IrTypes::unit();
        return IrTypes::any();
    }
    if (const IrTypeMap* m = irAs<IrTypeMap>(receiverType)) {
        if (name == "get") return m->value;
        if (name == "put" || name == "clear") return IrTypes::unit();
        if (name == "containsKey") return IrTypes::boolean();
        return IrTypes::any();
    }
    if (irIs<IrTypeString>(receiverType)) {
        if (name == "toUpperCase" || name == "toLowerCase" || name == "trim" || name == "replace") return IrTypes::string();
        if (name == "contains" || name == "startsWith" || name == "endsWith") return IrTypes::boolean();
        if (name == "split") return make(arena, IrTypeArray{IrTypes::string(), std::nullopt});
        if (name == "indexOf") return IrTypes::intType();
        return IrTypes::any();
    }
    return IrTypes::any();
}

/** The operand-type key an operator overload is registered under. */
std::optional<std::string> IrGenerator::operandKeyOf(const IrType& type) {
    if (const IrTypeNamed* n = irAs<IrTypeNamed>(type)) return n->name;
    if (const IrTypePointer* p = irAs<IrTypePointer>(type)) return operandKeyOf(p->inner);
    if (const IrTypeNullable* n = irAs<IrTypeNullable>(type)) return operandKeyOf(n->inner);
    return toString(type);
}

std::optional<std::string> IrGenerator::operatorMethodName(TokenType op) {
    switch (op) {
        case TokenType::PLUS: return std::string("plus");
        case TokenType::MINUS: return std::string("minus");
        case TokenType::STAR: return std::string("times");
        case TokenType::SLASH: return std::string("div");
        case TokenType::PERCENT: return std::string("mod");
        case TokenType::EQUAL_EQUAL: return std::string("equals");
        default: return std::nullopt;
    }
}

/** The `impl oper<OP> for Type` method name for [op] (e.g. PLUS -> "oper+"). */
std::optional<std::string> IrGenerator::operOverloadName(TokenType op) {
    switch (op) {
        case TokenType::PLUS: return std::string("oper+");
        case TokenType::MINUS: return std::string("oper-");
        case TokenType::STAR: return std::string("oper*");
        case TokenType::SLASH: return std::string("oper/");
        case TokenType::PERCENT: return std::string("oper%");
        case TokenType::EQUAL_EQUAL: return std::string("oper==");
        case TokenType::BANG_EQUAL: return std::string("oper!=");
        case TokenType::LESS: return std::string("oper<");
        case TokenType::LESS_EQUAL: return std::string("oper<=");
        case TokenType::GREATER: return std::string("oper>");
        case TokenType::GREATER_EQUAL: return std::string("oper>=");
        case TokenType::TILDE: return std::string("oper~");
        default: return std::nullopt;
    }
}

/** The return type of the function being lowered; Any outside one. */
IrType IrGenerator::currentReturnType() {
    if (currentTraceOwner) {
        if (const FunctionSymbol* f = table.lookupFunction(*currentTraceOwner)) return f->returnType;
    }
    return IrTypes::any();
}

/** The annotated type, or Any when the declaration infers it (or it does not resolve). */
IrType IrGenerator::typeAnnotationOrNull(const TypeAnnotation& ann) {
    if (!ann.ref) return IrTypes::any();
    try {
        return resolveType(ann.ref);
    } catch (const CompileFailure&) {
        return IrTypes::any();
    }
}

/**
 * [value] as the payload a variant declares for it: a concrete pack stored
 * where a spec is declared is converted, and so is a number, a vector or an
 * optional one of another type than declared - how many bytes a payload takes
 * is its declared type's, whatever the value given for it (`5` or `null` for an
 * `Int?`).
 */
IrExpr IrGenerator::asPayload(const IrExpr& value, const IrType& declared) {
    IrExpr widened = coerceToFloat(value, declared);
    auto bits = [](const IrType& type) {
        return IrTypes::isInteger(type) || IrTypes::isFloat(type) || irIs<IrTypeVector>(type) || irIs<IrTypeBool>(type) || irIs<IrTypeChar>(type) ||
               irIs<IrTypeUnit>(type);
    };
    const IrTypeNullable* optional = irAs<IrTypeNullable>(declared);
    bool flagged = optional && (bits(optional->inner) || irIs<IrTypeAny>(optional->inner));
    if ((bits(declared) || flagged) && !irEquals(typeOf(widened), declared)) {
        return make(arena, IrExprNumCast{widened, declared});
    }
    const IrTypeNamed* spec = irAs<IrTypeNamed>(declared);
    if (!spec) return widened;
    const IrTypeNamed* actual = irAs<IrTypeNamed>(typeOf(widened));
    if (!actual) return widened;
    if (actual->name == spec->name || !table.lookupSpec(spec->name)) return widened;
    return make(arena, IrExprNumCast{widened, declared});
}

/**
 * [value] given to a [slot] its callee's code holds a type parameter in, where
 * the call binds that parameter to [bound]. Generic code is erased, so a pack
 * given where the parameter is a spec goes as the view the spec's code
 * expects, made here, where the spec is known. So does a number given where
 * the parameter is an optional one (`Int?`): the slot holds an optional's cell.
 */
IrExpr IrGenerator::seenAsBound(const IrExpr& value, const IrType& slot, const IrType& bound) {
    const IrTypeNullable* optionalSlot = irAs<IrTypeNullable>(slot);
    const IrTypeNullable* optionalBound = irAs<IrTypeNullable>(bound);
    if (irIs<IrTypeAny>(optionalSlot ? optionalSlot->inner : slot) &&
        IrTypes::optionalInCell(optionalSlot && optionalBound ? optionalBound->inner : bound)) {
        const IrExprVar* var = as<IrExprVar>(value);
        return var && var->name == "__null" ? value : intoNullable(value, bound);
    }
    if (!irIs<IrTypeAny>(slot)) return value;
    // `id<Long>(5_000_000_000)`: a literal is read at the width the call binds the parameter to.
    if (IrExpr at = integerConstantAt(value, bound)) return at;
    const IrTypeNamed* spec = irAs<IrTypeNamed>(bound);
    const IrTypeNamed* actual = irAs<IrTypeNamed>(typeOf(value));
    if (!spec || !actual || actual->name == spec->name) return value;
    const SpecSymbol* symbol = table.lookupSpec(spec->name);
    if (!symbol || symbol->isDecorator || !table.conformsTo(actual->name, spec->name)) return value;
    return make(arena, IrExprNumCast{value, bound});
}

/** Argument [index] of a call through a spec to a member [declared], whose signature here is [required]. */
IrExpr IrGenerator::givenToSpec(const Expr& argument, const SpecMethodSig& declared, const SpecMethodSig& required, size_t index) {
    IrExpr value = lowerExpr(argument);
    if (index >= required.paramTypes.size()) return value;
    const IrType& bound = required.paramTypes[index];
    value = coerceToFloat(value, bound);
    // The implementer's code holds a type parameter in an erased slot.
    bool erased = index < declared.paramTypes.size() && !irEquals(declared.paramTypes[index], bound);
    return erased ? seenAsBound(value, IrTypes::any(), bound) : value;
}

/** The type an `if` expression's two branches meet at. */
IrType IrGenerator::branchJoin(const IrExpr& thenExpr, const IrExpr& elseExpr) {
    auto isNull = [](const IrExpr& e) {
        const IrExprVar* v = as<IrExprVar>(e);
        return v && v->name == "__null";
    };
    auto nullable = [&](const IrType& type) -> IrType { return irIs<IrTypeNullable>(type) ? type : IrType(make(arena, IrTypeNullable{type})); };
    IrType a = typeOf(thenExpr);
    IrType b = typeOf(elseExpr);
    if (irIs<IrTypeNothing>(a)) return b;
    if (irIs<IrTypeNothing>(b)) return a;
    if (isNull(thenExpr) && !isNull(elseExpr)) return nullable(b);
    if (isNull(elseExpr) && !isNull(thenExpr)) return nullable(a);
    if (const IrTypeNullable* bn = irAs<IrTypeNullable>(b); !irIs<IrTypeNullable>(a) && bn && irEquals(bn->inner, a)) return b;
    // A pack and a spec it implements meet at the spec.
    auto implemented = [&](const IrType& pack, const IrType& spec) {
        const IrTypeNamed* p = irAs<IrTypeNamed>(pack);
        const IrTypeNamed* s = irAs<IrTypeNamed>(spec);
        return p && s && p->name != s->name && table.lookupSpec(s->name) && !table.lookupSpec(p->name) && table.conformsTo(p->name, s->name);
    };
    if (implemented(a, b)) return b;
    if (implemented(b, a)) return a;
    // A literal has no width of its own to insist on, nor has `count * 0.5`.
    auto unstated = [&](const IrExpr& e) { return isNumberLiteral(e) || realConstantAt(e, IrTypes::doubleType()); };
    if (IrTypes::isNumeric(a) && IrTypes::isNumeric(b) && !irEquals(a, b)) {
        // A real literal may adopt a real width, but never an integer one.
        if (IrTypes::isFloat(a) != IrTypes::isFloat(b)) return IrTypes::isFloat(a) ? a : b;
        bool first = unstated(thenExpr), second = unstated(elseExpr);
        if (first && second) return IrTypes::isFloat(a) ? a : b;
        if (first) return b;
    }
    return a;
}

/** [value], one of several an expression of [type] can give, as a number of that type: the `0` of `ratio catch 0`. */
IrExpr IrGenerator::numberAs(const IrExpr& value, const IrType& type) {
    return IrTypes::isNumeric(type) && IrTypes::isNumeric(typeOf(value)) ? asPayload(value, type) : value;
}

bool IrGenerator::isNumberLiteral(const IrExpr& e) { return is<IrExprIntLiteral>(e) || is<IrExprDoubleLiteral>(e); }

/**
 * A tuple written in place, built at the type of the [slot] it is passed to.
 * [bound] is what that slot is where the call binds its type parameters, or none
 * when the call does not say. A local's tuple that code reading a [slot] would
 * not find the parts of, a `(String, Int?)` given as an `(A, B)`, is built
 * again there from its parts.
 */
IrExpr IrGenerator::tupleAtSlot(const IrExpr& value, const IrType& slot, const IrType& bound) {
    const IrTypeTuple* slotTuple = irAs<IrTypeTuple>(slot);
    if (!slotTuple) return value;
    if (const IrExprTupleLit* tuple = as<IrExprTupleLit>(value)) {
        if (irEquals(tuple->type, slot) || tuple->elements.size() != slotTuple->elements.size()) return value;
        return make(arena, IrExprTupleLit{partsAtSlots(tuple->elements, *slotTuple, bound), slot});
    }
    const IrExprCall* take = as<IrExprCall>(value);
    if (take && (take->name != "__take" || take->args.size() != 1)) take = nullptr;
    const IrExpr& local = take ? take->args.front() : value;
    IrType type = typeOf(local);
    if (!is<IrExprVar>(local) || !irIs<IrTypeTuple>(type) || IrTypes::sameTupleSlots(type, slot)) return value;
    // Read in place: a part only its owner may give away is not copied here.
    if (!take && !copiedByValue(type)) return value;
    std::vector<IrExpr> parts;
    const std::vector<IrType>& types = irCast<IrTypeTuple>(type).elements;
    for (size_t i = 0; i < types.size(); i++) {
        IrExpr part = make(arena, IrExprTupleAccess{local, (int32_t)i, types[i]});
        parts.push_back(take && movedOut(types[i]) ? call("__take", {part}, types[i]) : part);
    }
    return make(arena, IrExprTupleLit{partsAtSlots(std::move(parts), *slotTuple, bound), slot});
}

/** The [parts] of a tuple built at type [slots], each seen as what [bound], if it is a tuple, says its slot is. */
std::vector<IrExpr> IrGenerator::partsAtSlots(std::vector<IrExpr> parts, const IrTypeTuple& slots, const IrType& bound) {
    const IrTypeTuple* types = bound ? irAs<IrTypeTuple>(bound) : nullptr;
    if (!types || types->elements.size() != parts.size()) return parts;
    for (size_t i = 0; i < parts.size(); i++) parts[i] = seenAsBound(parts[i], slots.elements[i], types->elements[i]);
    return parts;
}

/** [expr] as an operand of float arithmetic of type [target]: a literal read at it, any other number converted. */
IrExpr IrGenerator::promotedOperand(const IrExpr& expr, const IrType& target) {
    IrType type = typeOf(expr);
    if (irEquals(type, target) || !IrTypes::isNumeric(type)) return expr;
    if (const IrExprDoubleLiteral* d = as<IrExprDoubleLiteral>(expr)) {
        IrExprDoubleLiteral c = *d;
        c.type = target;
        return make(arena, std::move(c));
    }
    if (const IrExprUnary* u = as<IrExprUnary>(expr); u && u->op == IrUnaryOp::NEG && is<IrExprDoubleLiteral>(u->operand)) {
        IrExprUnary c = *u;
        c.operand = promotedOperand(u->operand, target);
        c.type = target;
        return make(arena, std::move(c));
    }
    if (IrExpr real = realConstantAt(expr, target)) return real;
    return make(arena, IrExprNumCast{heldWhole(arena, expr), target, IrTypes::isInteger(type)});
}

IrExpr IrGenerator::coerceToFloat(const IrExpr& expr, const IrType& target) {
    IrType type = typeOf(expr);
    if (irEquals(target, type)) return expr;
    // What lands in a `Double?` is a `Double`, or null.
    if (const IrTypeNullable* optional = irAs<IrTypeNullable>(target); optional && IrTypes::isNumeric(optional->inner)) {
        if (IrTypes::isNumeric(type)) return coerceToFloat(expr, optional->inner);
        const IrExprIfExpr* choice = as<IrExprIfExpr>(expr);
        if (!choice || !irIs<IrTypeNullable>(type)) return expr;
        IrExprIfExpr c = *choice;
        c.thenExpr = coerceToFloat(choice->thenExpr, target);
        c.elseExpr = coerceToFloat(choice->elseExpr, target);
        c.type = target;
        return make(arena, std::move(c));
    }
    // `2 * 3` landing in a `Cent` is computed in a `Cent`; `0.1 * 3` landing in a `Double` is not computed in a `Float`.
    if (is<IrExprBinary>(expr) || is<IrExprUnary>(expr) || is<IrExprIfExpr>(expr)) {
        if (IrExpr at = integerConstantAt(expr, target)) return at;
        if (IrExpr at = realConstantAt(expr, target)) return at;
    }
    // `if ready then 1 else 0` landing in a `Double` answers a `Double` from either branch.
    if (const IrExprIfExpr* choice = as<IrExprIfExpr>(expr); choice && IrTypes::isNumeric(target) && IrTypes::isNumeric(type)) {
        IrExprIfExpr c = *choice;
        c.thenExpr = coerceToFloat(choice->thenExpr, target);
        c.elseExpr = coerceToFloat(choice->elseExpr, target);
        c.type = target;
        if (irEquals(typeOf(c.thenExpr), target) && irEquals(typeOf(c.elseExpr), target)) return make(arena, std::move(c));
    }
    if (IrTypes::isNumeric(target) && (IrTypes::isInteger(type) || IrTypes::isFloat(type)) && isUntypedIntConstant(expr)) {
        // Context selects the literal's representation before emission.
        if (const IrExprIntLiteral* i = as<IrExprIntLiteral>(expr); i && IrTypes::isInteger(target)) {
            IrExprIntLiteral c = *i;
            c.type = target;
            return make(arena, std::move(c));
        }
        if (const IrExprDoubleLiteral* d = as<IrExprDoubleLiteral>(expr); d && IrTypes::isFloat(target)) {
            IrExprDoubleLiteral c = *d;
            c.type = target;
            return make(arena, std::move(c));
        }
        if (const IrExprUnary* u = as<IrExprUnary>(expr); u && u->op == IrUnaryOp::NEG) {
            IrExprUnary c = *u;
            c.operand = coerceToFloat(u->operand, target);
            c.type = target;
            return make(arena, std::move(c));
        }
        return make(arena, IrExprNumCast{heldWhole(arena, expr), target, true});
    }
    return expr;
}

/** [expr] read at the integer type [target] when it is integer literals alone still at the default width. */
IrExpr IrGenerator::integerConstantAt(const IrExpr& expr, const IrType& target) {
    if (!IrTypes::isInteger(target)) return IrExpr{};
    switch (expr.kind()) {
        case IrExprKind::IntLiteral: {
            const IrExprIntLiteral& i = cast<IrExprIntLiteral>(expr);
            if (!irEquals(i.type, IrTypes::defaultInt())) return IrExpr{};
            IrExprIntLiteral c = i;
            c.type = target;
            return make(arena, std::move(c));
        }
        case IrExprKind::Unary: {
            const IrExprUnary& u = cast<IrExprUnary>(expr);
            if (u.op != IrUnaryOp::NEG) return IrExpr{};
            IrExpr operand = integerConstantAt(u.operand, target);
            if (!operand) return IrExpr{};
            IrExprUnary c = u;
            c.operand = operand;
            c.type = target;
            return make(arena, std::move(c));
        }
        case IrExprKind::Binary: {
            const IrExprBinary& b = cast<IrExprBinary>(expr);
            bool integerOp = b.op == IrBinaryOp::ADD || b.op == IrBinaryOp::SUB || b.op == IrBinaryOp::MUL || b.op == IrBinaryOp::DIV ||
                             b.op == IrBinaryOp::MOD || b.op == IrBinaryOp::BIT_AND || b.op == IrBinaryOp::BIT_OR || b.op == IrBinaryOp::BIT_XOR ||
                             isShift(b.op);
            if (!integerOp || !irEquals(b.type, IrTypes::defaultInt())) return IrExpr{};
            IrExpr left = integerConstantAt(b.left, target);
            if (!left) return IrExpr{};
            IrExpr right = integerConstantAt(b.right, target);
            if (!right) return IrExpr{};
            IrExprBinary c = b;
            c.left = left;
            c.right = right;
            c.type = target;
            return make(arena, std::move(c));
        }
        default:
            return IrExpr{};
    }
}

/** [expr] computed at the floating-point type [target] when it is real literals and whole numbers, at the default real type. */
IrExpr IrGenerator::realConstantAt(const IrExpr& expr, const IrType& target) {
    if (!IrTypes::isFloat(target)) return IrExpr{};
    std::function<IrExpr(const IrExpr&)> arithmetic = [&](const IrExpr& e) -> IrExpr {
        if (const IrExprDoubleLiteral* d = as<IrExprDoubleLiteral>(e); d && irEquals(d->type, IrTypes::defaultFloat())) {
            IrExprDoubleLiteral c = *d;
            c.type = target;
            return make(arena, std::move(c));
        }
        // `3` or `count` beside a real is already promoted to the default real type.
        if (const IrExprNumCast* n = as<IrExprNumCast>(e); n && n->implied && irEquals(n->type, IrTypes::defaultFloat())) {
            IrExprNumCast c = *n;
            c.type = target;
            return make(arena, std::move(c));
        }
        if (const IrExprUnary* u = as<IrExprUnary>(e); u && u->op == IrUnaryOp::NEG) {
            IrExpr operand = arithmetic(u->operand);
            if (!operand) return IrExpr{};
            IrExprUnary c = *u;
            c.operand = operand;
            c.type = target;
            return make(arena, std::move(c));
        }
        if (const IrExprIfExpr* i = as<IrExprIfExpr>(e); i && irEquals(i->type, IrTypes::defaultFloat())) {
            IrExpr chosen = arithmetic(i->thenExpr);
            IrExpr otherwise = arithmetic(i->elseExpr);
            if (!chosen || !otherwise) return IrExpr{};
            IrExprIfExpr c = *i;
            c.thenExpr = chosen;
            c.elseExpr = otherwise;
            c.type = target;
            return make(arena, std::move(c));
        }
        if (const IrExprBinary* b = as<IrExprBinary>(e)) {
            bool arithmeticOp = b->op == IrBinaryOp::ADD || b->op == IrBinaryOp::SUB || b->op == IrBinaryOp::MUL || b->op == IrBinaryOp::DIV ||
                                b->op == IrBinaryOp::MOD;
            if (arithmeticOp && irEquals(b->type, IrTypes::defaultFloat())) {
                IrExpr left = arithmetic(b->left);
                IrExpr right = arithmetic(b->right);
                if (!left || !right) return IrExpr{};
                IrExprBinary c = *b;
                c.left = left;
                c.right = right;
                c.type = target;
                return make(arena, std::move(c));
            }
        }
        return IrExpr{};
    };
    return arithmetic(expr);
}

/** True for a numeric constant the resolver would have let adopt another type. */
void IrGenerator::refuseWideLiterals(const IrProgram& program) {
    if (wideLiterals.empty()) return;
    std::vector<IrExpr> left;
    IrRewriting::Rewriter walk{arena, {}, {}, {}, {}, true};
    walk.instead = [&](const IrExpr& e) -> IrExpr {
        const IrExprUnary* u = as<IrExprUnary>(e);
        const IrExprIntLiteral* negated = u && u->op == IrUnaryOp::NEG ? as<IrExprIntLiteral>(u->operand) : nullptr;
        if (negated && !exceedsInt(*negated, true)) return e;
        const IrExprIntLiteral* literal = as<IrExprIntLiteral>(e);
        if (literal && irEquals(literal->type, IrTypes::defaultInt()) && exceedsInt(*literal)) left.push_back(e);
        const IrExprLambda* closure = as<IrExprLambda>(e);
        if (!closure) return IrExpr{};
        for (const auto& [_, value] : closure->captureInitializers) walk.expr(value);
        walk.all(closure->body);
        return e;
    };
    for (const IrTopLevel& item : program.items) {
        walk.refused = false;
        if (const IrTopLevelFunc* f = as<IrTopLevelFunc>(item)) walk.all(f->function.body);
        if (const IrTopLevelTest* t = as<IrTopLevelTest>(item)) walk.all(t->body);
        if (const IrTopLevelGlobal* g = as<IrTopLevelGlobal>(item)) walk.stmt(g->stmt);
    }
    for (const auto& [literal, line] : wideLiterals) {
        if (std::none_of(left.begin(), left.end(), [&](const IrExpr& e) { return same(e, literal); })) continue;
        const IrExprIntLiteral& written = cast<IrExprIntLiteral>(literal);
        std::string message = "line " + str(line) + ": integer literal " + written.text.value_or(str(written.value)) + " does not fit Int";
        if (!contains(errors, message)) errors.push_back(message);
    }
}

bool IrGenerator::isUntypedIntConstant(const IrExpr& expr) {
    if (const IrExprDoubleLiteral* d = as<IrExprDoubleLiteral>(expr)) return irEquals(d->type, IrTypes::defaultFloat());
    if (const IrExprIntLiteral* i = as<IrExprIntLiteral>(expr)) return irEquals(i->type, IrTypes::defaultInt());
    if (const IrExprUnary* u = as<IrExprUnary>(expr)) return u->op == IrUnaryOp::NEG && isUntypedIntConstant(u->operand);
    return false;
}

/** An integer literal written without a width, or arithmetic on such literals alone. */
bool IrGenerator::isUntypedIntegerLiteral(const Expr& expr) {
    switch (expr.kind()) {
        case ExprKind::IntLiteral: return true;
        case ExprKind::Grouping: return isUntypedIntegerLiteral(cast<ExprGrouping>(expr).expr);
        case ExprKind::Unary: return cast<ExprUnary>(expr).op == TokenType::MINUS && isUntypedIntegerLiteral(cast<ExprUnary>(expr).operand);
        case ExprKind::Binary: {
            const ExprBinary& b = cast<ExprBinary>(expr);
            bool literalArithmetic = b.op == TokenType::PLUS || b.op == TokenType::MINUS || b.op == TokenType::STAR || b.op == TokenType::SLASH ||
                                     b.op == TokenType::PERCENT || b.op == TokenType::AMP || b.op == TokenType::PIPE || b.op == TokenType::CARET ||
                                     isShift(b.op);
            return literalArithmetic && isUntypedIntegerLiteral(b.left) && isUntypedIntegerLiteral(b.right);
        }
        default: return false;
    }
}

IrType IrGenerator::numericResultType(const IrType& a, const IrType& b) {
    if (irEquals(a, b)) return a;
    if (!IrTypes::isNumeric(a) || !IrTypes::isNumeric(b)) return a;
    if (IrTypes::isFloat(a) || IrTypes::isFloat(b)) {
        if (irIs<IrTypeQuad>(a) || irIs<IrTypeQuad>(b)) return IrTypes::quad();
        if (irIs<IrTypeDouble>(a) || irIs<IrTypeDouble>(b)) return IrTypes::doubleType();
        return IrTypes::floatType();
    }
    const IrTypeInteger* ai = irAs<IrTypeInteger>(a);
    const IrTypeInteger* bi = irAs<IrTypeInteger>(b);
    int32_t aBits = ai ? ai->bits : 64;
    int32_t bBits = bi ? bi->bits : 64;
    return aBits >= bBits ? a : b;
}

IrBinaryOp IrGenerator::lowerBinaryOp(TokenType op) {
    switch (op) {
        case TokenType::PLUS: return IrBinaryOp::ADD;
        case TokenType::MINUS: return IrBinaryOp::SUB;
        case TokenType::STAR: return IrBinaryOp::MUL;
        case TokenType::SLASH: return IrBinaryOp::DIV;
        case TokenType::PERCENT: return IrBinaryOp::MOD;
        case TokenType::EQUAL_EQUAL: return IrBinaryOp::EQ;
        case TokenType::BANG_EQUAL: return IrBinaryOp::NEQ;
        case TokenType::LESS: return IrBinaryOp::LT;
        case TokenType::LESS_EQUAL: return IrBinaryOp::LTE;
        case TokenType::GREATER: return IrBinaryOp::GT;
        case TokenType::GREATER_EQUAL: return IrBinaryOp::GTE;
        case TokenType::AND_AND: return IrBinaryOp::AND;
        case TokenType::OR_OR: return IrBinaryOp::OR;
        case TokenType::AMP: return IrBinaryOp::BIT_AND;
        case TokenType::PIPE: return IrBinaryOp::BIT_OR;
        case TokenType::CARET: return IrBinaryOp::BIT_XOR;
        case TokenType::SHIFT_LEFT: return IrBinaryOp::SHL;
        case TokenType::SHIFT_RIGHT: return IrBinaryOp::SHR;
        case TokenType::SHIFT_RIGHT_UNSIGNED: return IrBinaryOp::USHR;
        default: fail(std::string("Unknown binary op: ") + tokenTypeName(op));
    }
}

IrType IrGenerator::resolveTypeAnnotation(const TypeAnnotation& ann, const IrExpr& init) {
    // A binding declared as a type parameter is an erased eight-byte slot, as a parameter of that type is.
    if (ann.ref) return resolveType(ann.ref, scopeTypeParams);
    return typeOf(init);
}

/**
 * The value of every field of [structType], in field order: what [supplied] gave
 * it, or its own default, lowered with the earlier fields bound to their values.
 * A default is the pack's own code: [drops] describes the pack's type parameters.
 * One written at the call is the caller's, for a field of the pack [built] so.
 */
std::vector<IrExpr> IrGenerator::loweredFieldValues(const StructType& structType, const std::vector<Expr>& supplied,
                                                    const std::vector<TypeRef>& built, const std::vector<IrType>& typeArgs /*= {}*/,
                                                    const OrderedMap<std::string, IrExpr>& drops /*= {}*/) {
    std::optional<OrderedMap<std::string, IrExpr>> saved = constructionBindings;
    struct Restore {
        IrGenerator& self;
        std::optional<OrderedMap<std::string, IrExpr>> saved;
        ~Restore() { self.constructionBindings = std::move(saved); }
    } restore{*this, saved};
    OrderedMap<std::string, IrExpr> bindings;
    std::vector<IrExpr> values;
    for (size_t i = 0; i < structType.fields.size(); i++) {
        const StructField& field = structType.fields[i];
        Expr given = i < supplied.size() ? supplied[i] : Expr{};
        if (given) constructionBindings = saved;
        else constructionBindings = bindings;
        // A field declared as a type parameter takes the call's argument for it.
        IrType type = field.typeParamIndex >= 0 && (size_t)field.typeParamIndex < typeArgs.size() ? typeArgs[(size_t)field.typeParamIndex] : field.type;
        // So does a `T?`: what it is given is a value of the argument, or null.
        const TypeRefNullable* optional = as<TypeRefNullable>(field.typeRef);
        if (const TypeRefNamed* inner = optional ? as<TypeRefNamed>(optional->inner) : nullptr; inner && inner->args.empty()) {
            auto at = std::find(structType.typeParams.begin(), structType.typeParams.end(), inner->name);
            size_t index = (size_t)(at - structType.typeParams.begin());
            if (index < typeArgs.size()) type = make(arena, IrTypeNullable{typeArgs[index]});
        }
        Expr source = given ? given : field.default_ ? field.default_ : Expr(make(arena, ExprNullLiteral{}));
        // `Pair(1, 0)` of a `Number` type parameter holds the numbers at that parameter's type.
        TypeRef heldRef = builtWith(structType.name, built, field.typeRef);
        IrExpr held = numberLiteralAs(source, heldRef);
        if (!held) {
            held = given ? expecting(heldRef, [&] { return lowerExpr(source); })
                         : defaulting(field.typeRef, drops, [&] { return lowerExpr(source); });
        }
        IrExpr lowered = coerceToFloat(held, type);
        IrExpr value = lentRef(field.typeRef) ? lowered : withImplicitCopy(source, lowered);
        // So does one declared as a borrow of a type parameter: either is a pack's view where the argument is a spec.
        int32_t bound = field.typeParamIndex;
        if (const TypeRefNamed* named = as<TypeRefNamed>(stripRef(field.typeRef)); bound < 0 && named && named->args.empty()) {
            auto at = std::find(structType.typeParams.begin(), structType.typeParams.end(), named->name);
            if (at != structType.typeParams.end()) bound = (int32_t)(at - structType.typeParams.begin());
        }
        if (bound >= 0 && (size_t)bound < typeArgs.size()) value = seenAsBound(value, field.type, typeArgs[(size_t)bound]);
        values.push_back(value);
        bindings.set(field.name, value);
    }
    return values;
}

/** `.Name`, `.name(…)` or `.(…)` once [owner] is known to be the type the dot meant. */
IrExpr IrGenerator::lowerInferredMember(const ExprInferredMember& expr, const std::optional<std::string>& owner) {
    // `::name(args)`: the static the resolver found, or the call as written.
    if (expr.scopeCall) {
        std::optional<std::string> found = owner ? table.inferredStatic(*owner, expr.name) : std::nullopt;
        if (!found) return lowerExpr(expr.scopeCall);
        return lowerExpr(make(arena, ExprCall{*found, expr.ctorArgs ? *expr.ctorArgs : std::vector<Expr>{}, expr.line, expr.column, expr.length}));
    }
    // `::name`: the static value the resolver found, or the access as written.
    if (expr.scopeRead) {
        std::optional<std::string> found = owner ? table.inferredStaticValue(*owner, expr.name) : std::nullopt;
        if (!found) return lowerExpr(expr.scopeRead);
        return lowerExpr(make(arena, ExprIdentifier{*found, expr.line, expr.column, expr.length}));
    }
    if (!owner) fail("line " + std::to_string(expr.line) + ": '." + expr.name + "' was never resolved to a type");
    Expr ownerRef = make(arena, ExprIdentifier{*owner, expr.line, expr.column, u16len(*owner)});
    if (!expr.ctorArgs) {
        ExprMember m;
        m.target = ownerRef;
        m.name = expr.name;
        m.line = expr.line;
        m.column = expr.column;
        m.length = expr.length;
        return lowerExpr(make(arena, std::move(m)));
    }
    if (expr.name.empty()) {
        if (ExprCall* construction = table.inferredConstructionCall(arena, expr)) return lowerExpr(construction);
        return lowerExpr(make(arena, ExprCall{*owner, *expr.ctorArgs, expr.line, expr.column, u16len(*owner)}));
    }
    ExprMethodCall m;
    m.target = ownerRef;
    m.name = expr.name;
    m.args = *expr.ctorArgs;
    m.line = expr.line;
    m.column = expr.column;
    if (table.lookupSlot(*owner)) m.boundResult = table.lookupInferredConstruction(expr);
    return lowerExpr(make(arena, std::move(m)));
}

/**
 * Lowers the default of [func]'s parameter [parameter] at a call that leaves it
 * out; a bare name of a literal constant becomes that literal. [drops]
 * describes the type parameters the declaration names.
 */
IrExpr IrGenerator::lowerDefaultArgument(const Expr& defaultValue, const FunctionSymbol& func, size_t parameter,
                                         const OrderedMap<std::string, IrExpr>& drops) {
    const IrType& paramType = func.params[parameter].second;
    TypeRef declared = func.paramTypeRefs.size() == func.params.size() ? func.paramTypeRefs[parameter] : TypeRef{};
    // `phase: Phase = .Render` - the parameter's own type is what the dot meant.
    if (const ExprInferredMember* m = as<ExprInferredMember>(defaultValue)) {
        std::optional<std::string> owner;
        if (const IrTypeNamed* n = irAs<IrTypeNamed>(paramType)) owner = n->name;
        else if (const IrTypeNullable* nl = irAs<IrTypeNullable>(paramType)) {
            if (const IrTypeNamed* inner = irAs<IrTypeNamed>(nl->inner)) owner = inner->name;
        }
        if (owner) return defaulting(declared, drops, [&] { return lowerInferredMember(*m, owner); });
    }
    if (const ExprIdentifier* id = as<ExprIdentifier>(defaultValue)) {
        if (const IrExpr* constant = constantLiterals.get(id->name)) return *constant;
    }
    IrExpr lowered = defaulting(declared, drops, [&] { return lowerExpr(defaultValue); });
    // A default that still came out untyped would be emitted as an opaque pointer.
    if (const IrExprVar* v = as<IrExprVar>(lowered); v && irIs<IrTypeAny>(v->type) && !irIs<IrTypeAny>(paramType)) {
        if (const IrExpr* constant = constantLiterals.get(v->name)) return *constant;
    }
    return lowered;
}

/** A top-level `fin`/`let`/`inline fin` bound directly to a literal. */
std::optional<std::pair<std::string, IrExpr>> IrGenerator::literalConstant(const TopLevel& item) {
    std::string name;
    Expr initializer;
    if (const TopLevelFinDecl* f = as<TopLevelFinDecl>(item)) {
        if (f->threadlocal) return std::nullopt;
        name = f->name, initializer = f->initializer;
    } else if (const TopLevelLetDecl* l = as<TopLevelLetDecl>(item)) {
        name = l->name, initializer = l->initializer;
    } else if (const TopLevelInlineFin* i = as<TopLevelInlineFin>(item)) {
        name = i->name, initializer = i->initializer;
    } else {
        return std::nullopt;
    }
    IrExpr value;
    switch (initializer.kind()) {
        case ExprKind::IntLiteral: value = make(arena, IrExprIntLiteral{cast<ExprIntLiteral>(initializer).value}); break;
        case ExprKind::DoubleLiteral: {
            const ExprDoubleLiteral& d = cast<ExprDoubleLiteral>(initializer);
            value = make(arena, IrExprDoubleLiteral{d.value, IrTypes::defaultFloat(), d.text});
            break;
        }
        case ExprKind::BoolLiteral: value = make(arena, IrExprBoolLiteral{cast<ExprBoolLiteral>(initializer).value}); break;
        case ExprKind::CharLiteral: value = make(arena, IrExprCharLiteral{cast<ExprCharLiteral>(initializer).value}); break;
        case ExprKind::StringLiteral: value = make(arena, IrExprStringLiteral{cast<ExprStringLiteral>(initializer).value}); break;
        // `fin X = -1` parses as a negation of a literal, which is still a constant.
        case ExprKind::Unary: value = negatedLiteral(cast<ExprUnary>(initializer)); break;
        default: break;
    }
    if (!value) return std::nullopt;
    return std::make_pair(name, value);
}

/**
 * A global's initializer, read at the integer width the global declares as a
 * local's is: `fin big: Long = 3_000_000_000` holds a `Long`.
 */
IrExpr IrGenerator::lowerGlobalInitializer(const Expr& initializer, const TypeRef& declared) {
    IrType width = declared ? resolveType(declared) : IrType{};
    if (!width || !IrTypes::isInteger(width)) return lowerExpr(initializer);
    if (IrExpr literal = literalAtDeclaredType(initializer, width)) return literal;
    return coerceToFloat(lowerExpr(initializer), width);
}

/** A literal lowered at the width its declaration states, or none. */
IrExpr IrGenerator::literalAtDeclaredType(const Expr& expr, const IrType& declared) {
    if (!declared) return IrExpr{};
    // `fin x: ULong? = 18446744073709551615`: the literal is read at the width the optional holds.
    if (const IrTypeNullable* optional = irAs<IrTypeNullable>(declared); optional && IrTypes::isNumeric(optional->inner)) {
        return literalAtDeclaredType(expr, optional->inner);
    }
    if (const ExprGrouping* g = as<ExprGrouping>(expr)) return literalAtDeclaredType(g->expr, declared);
    if (const ExprIntLiteral* i = as<ExprIntLiteral>(expr); i && IrTypes::isInteger(declared)) {
        return make(arena, IrExprIntLiteral{i->value, declared, i->magnitude ? i->magnitude : i->text});
    }
    if (const ExprDoubleLiteral* d = as<ExprDoubleLiteral>(expr); d && IrTypes::isFloat(declared)) {
        return make(arena, IrExprDoubleLiteral{d->value, declared, d->text});
    }
    if (const ExprUnary* u = as<ExprUnary>(expr); u && u->op == TokenType::MINUS) {
        IrExpr inner = literalAtDeclaredType(u->operand, declared);
        if (const IrExprIntLiteral* i = as<IrExprIntLiteral>(inner)) {
            return make(arena, IrExprIntLiteral{(int64_t)(0 - (uint64_t)i->value), declared,
                                                i->text ? std::optional<std::string>("-" + *i->text) : std::nullopt});
        }
        if (const IrExprDoubleLiteral* d = as<IrExprDoubleLiteral>(inner)) {
            return make(arena, IrExprDoubleLiteral{-d->value, declared, d->text ? std::optional<std::string>("-" + *d->text) : std::nullopt});
        }
        return IrExpr{};
    }
    return IrExpr{};
}

/** `-<literal>` folded to a literal, or none when it is anything else. */
IrExpr IrGenerator::negatedLiteral(const ExprUnary& expr) {
    if (expr.op != TokenType::MINUS) return IrExpr{};
    // A 128-bit literal is negated on its digits: the value beside them is only the low 64 bits.
    if (const ExprIntLiteral* i = as<ExprIntLiteral>(expr.operand)) {
        std::optional<std::string> digits = i->magnitude ? i->magnitude : i->text;
        return make(arena, IrExprIntLiteral{(int64_t)(0 - (uint64_t)i->value), IrTypes::intType(),
                                            digits ? std::optional<std::string>("-" + *digits) : std::nullopt});
    }
    if (const ExprDoubleLiteral* d = as<ExprDoubleLiteral>(expr.operand)) {
        return make(arena, IrExprDoubleLiteral{-d->value, IrTypes::defaultFloat(), d->text ? std::optional<std::string>("-" + *d->text) : std::nullopt});
    }
    return IrExpr{};
}

IrExpr IrGenerator::defaultValueForType(const IrType& type) {
    switch (type.kind()) {
        // Every integer starts at zero, whatever its width.
        case IrTypeKind::Integer:
        case IrTypeKind::ISize:
        case IrTypeKind::USize:
            return make(arena, IrExprIntLiteral{0, type});
        case IrTypeKind::Double:
        case IrTypeKind::Float:
            return make(arena, IrExprDoubleLiteral{0.0, type});
        case IrTypeKind::String: return make(arena, IrExprStringLiteral{""});
        case IrTypeKind::Bool: return make(arena, IrExprBoolLiteral{false});
        case IrTypeKind::Char: return make(arena, IrExprCharLiteral{0});
        default: return var("__null", IrTypes::any());
    }
}

}  // namespace azora
