// TypeResolver: resolveExpr and its dispatch, names, unary and binary operators,
// and the expression kinds that need no call or member lookup. Calls are in
// calls.cc, indexing/members/method calls in members.cc, lambdas in lambdas.cc.
#include "semantic/type_resolver.h"

#include "base/collections.h"
#include "base/failure.h"
#include "base/text.h"
#include "frontend/ast_util.h"
#include "ir/mangling.h"
#include "semantic/comparison_dispatch.h"
#include "semantic/spec_members.h"
#include "semantic/member_types.h"
#include "semantic/optional_narrowing.h"

#include <algorithm>

namespace azora {

namespace {

/** Bytes an integer or Char of [type] takes. */
int32_t integerBytes(const IrType& type) {
    if (const IrTypeInteger* integer = irAs<IrTypeInteger>(type)) return (integer->bits + 7) / 8;
    return irIs<IrTypeChar>(type) ? 4 : 8;
}

/**
 * Bytes `as*` reads from a number or vector of [type]: a whole-byte integer up
 * to 64 bits (ISize and USize are 64), a Float or Char (4), a Double (8), a
 * vector (every lane); 0 for a number whose bits it reads only as another
 * integer's (Cent, UCent, `Int<7>`) or not at all (Half, Quad).
 */
int32_t reinterpretBytes(const IrType& type) {
    if (const IrTypeInteger* integer = irAs<IrTypeInteger>(type)) return integer->bits % 8 == 0 && integer->bits <= 64 ? integer->bits / 8 : 0;
    if (irIs<IrTypeISize>(type) || irIs<IrTypeUSize>(type)) return 8;
    if (irIs<IrTypeFloat>(type) || irIs<IrTypeChar>(type)) return 4;
    if (irIs<IrTypeDouble>(type)) return 8;
    if (const IrTypeVector* vector = irAs<IrTypeVector>(type)) return vector->lanes * IrTypes::laneBytes(type);
    return 0;
}

bool isIntegerOrChar(const IrType& type) { return IrTypes::isInteger(type) || irIs<IrTypeChar>(type); }

}  // namespace

IrType TypeResolver::resolveExpr(const Expr& expr) {
    IrType type = resolveExprInner(expr);
    if (type && (is<ExprIndex>(expr) || lenders.contains(nodeId(expr)))) lentTypes[nodeId(expr)] = type;
    if (type && (is<ExprCall>(expr) || is<ExprMethodCall>(expr) || is<ExprMember>(expr) || is<ExprSafeMember>(expr) || is<ExprTupleAccess>(expr) || is<ExprInferredMember>(expr))) {
        partTypes[nodeId(expr)] = type;
    }
    if (table.semanticFacts.enabled) {
        OrderedMap<std::string, std::shared_ptr<VariableSymbol>> visible = table.visibleVariables();
        // A call evaluated at compile time is still the call that was written.
        if (const ExprCall* call = table.semanticFacts.foldedCall(expr)) {
            Expr written(const_cast<ExprCall*>(call));
            if (const FunctionSymbol* function = table.lookupFunction(call->callee)) table.semanticFacts.callable(written, *function);
            table.semanticFacts.expression(written, type, visible);
        }
        table.semanticFacts.expression(expr, type, visible);
    }
    return type;
}

// Both a numeric member and a pattern read the same part. Record its borrow
// here, while the instantiated type of the target is known.
IrType TypeResolver::tuplePart(const Expr& access, const IrTypeTuple& tuple, int32_t index) {
    if (index < 0 || (size_t)index >= tuple.elements.size()) {
        errors.push_back("line " + str(lineOf(access)) + ": tuple index " + str(index) + " out of bounds (tuple has " +
                         str((long long)tuple.elements.size()) + " elements)");
        return IrType{};
    }
    const IrType& part = tuple.elements[(size_t)index];
    if (const RefKind* kind = tuple.lent.get(index)) {
        lentResults[nodeId(access)] = make(arena, TypeRefReference{*kind, typeRefOf(arena, part)});
    }
    return part;
}

bool TypeResolver::canLendTuplePart(const Expr& value, RefKind kind) {
    if (const ExprGrouping* grouping = as<ExprGrouping>(value)) return canLendTuplePart(grouping->expr, kind);
    if (const ExprIfExpr* choice = as<ExprIfExpr>(value)) {
        return canLendTuplePart(choice->thenExpr, kind) && canLendTuplePart(choice->elseExpr, kind);
    }
    if (const ExprIsolated* written = as<ExprIsolated>(value)) {
        if (!isBorrow(written->op) || (kind == RefKind::MUTABLE && written->op == OwnershipOp::SHARE)) return false;
        return canLendTuplePart(written->value, kind);
    }
    if (const TypeRefReference* lent = lentIfThere(value)) return kind != RefKind::MUTABLE || lent->kind == RefKind::MUTABLE;
    return is<ExprDeref>(value) || is<ExprNullLiteral>(value) || ownedPlaceSpelling(value).has_value();
}

IrType TypeResolver::resolveExprInner(const Expr& expr) {
    switch (expr.kind()) {
        // Reached with no expected type: `.Name` on its own says nothing.
        case ExprKind::InferredMember: return resolveInferredMember(cast<ExprInferredMember>(expr), IrType{});
        case ExprKind::MapEntryArg:
            errors.push_back("line " + str(cast<ExprMapEntryArg>(expr).line) +
                             ": 'key: value' is only an argument of a macro that takes '[...${key: value}]' - no macro arm matched this invocation");
            return IrType{};
        case ExprKind::IntLiteral: return IrTypes::defaultInt();
        case ExprKind::DoubleLiteral: return IrTypes::defaultFloat();
        case ExprKind::StringLiteral: return IrTypes::string();
        case ExprKind::BoolLiteral: return IrTypes::boolean();
        case ExprKind::NullLiteral: return make(arena, IrTypeNullable{IrTypes::nothing()});
        case ExprKind::CharLiteral: return IrTypes::charType();
        case ExprKind::Identifier: return resolveIdentifier(cast<ExprIdentifier>(expr));
        case ExprKind::UpperScopeAccess: return resolveUpperScopeAccess(cast<ExprUpperScopeAccess>(expr));
        case ExprKind::Unary: return resolveUnary(cast<ExprUnary>(expr));
        case ExprKind::IncDec: return resolveIncDec(cast<ExprIncDec>(expr));
        case ExprKind::Binary: return resolveBinary(expr);
        case ExprKind::Call: return resolveCall(cast<ExprCall>(expr));
        case ExprKind::Grouping: return resolveExpr(cast<ExprGrouping>(expr).expr);
        case ExprKind::Range: return resolveRangeValue(expr);
        case ExprKind::ArrayLiteral: return resolveArrayLiteral(cast<ExprArrayLiteral>(expr));
        case ExprKind::SetLiteral: {
            const ExprSetLiteral& set = cast<ExprSetLiteral>(expr);
            if (set.elements.empty()) {
                errors.push_back("line " + str(set.line) + ": cannot infer element type of an empty set literal");
                return IrType{};
            }
            IrType elemType = resolveExpr(set.elements[0]);
            if (!elemType) return IrType{};
            for (size_t i = 1; i < set.elements.size(); i++) {
                IrType type = resolveExpr(set.elements[i]);
                if (!type) return IrType{};
                if (!irEquals(type, elemType)) {
                    errors.push_back("line " + str(set.line) + ": set elements must share a type, got " + toString(elemType) + " and " +
                                     toString(type));
                    return IrType{};
                }
            }
            return make(arena, IrTypeSet{elemType});
        }
        case ExprKind::Index: return resolveIndex(cast<ExprIndex>(expr));
        case ExprKind::Member: return resolveMember(expr);
        case ExprKind::MethodCall: return resolveMethodCall(cast<ExprMethodCall>(expr));
        case ExprKind::StringTemplate: {
            const ExprStringTemplate& tmpl = cast<ExprStringTemplate>(expr);
            for (const StringTemplatePart& part : tmpl.parts) {
                if (part.isLiteral) continue;
                // Primitives, enums and collections format themselves at
                // runtime. A pack does not, so one that never says how it
                // prints is refused here - the alternative is its private
                // layout (`{__type=Vec2, x=1, y=2}`) reaching program output.
                IrType partType = resolveExpr(part.expr);
                std::optional<std::string> refusal = undisplayable(partType);
                if (!refusal) refusal = unshownParameter(part.expr);
                if (refusal) errors.push_back("line " + str(tmpl.line) + ": cannot interpolate " + *refusal);
            }
            return IrTypes::string();
        }
        case ExprKind::TupleLit: {
            ExprTupleLit& tuple = cast<ExprTupleLit>(expr);
            // Each element is read at the width the expected tuple gives its
            // position, as a lone literal is at the width its binding gives it.
            IrType contextual;
            const IrTypeTuple* expected = nullptr;
            if (tuple.contextualType) {
                contextual = tryResolveType(tuple.contextualType, tuple.line);
                expected = irAs<IrTypeTuple>(contextual);
                if (expected && expected->elements.size() != tuple.elements.size()) expected = nullptr;
            }
            IrTypeTuple result;
            for (size_t i = 0; i < tuple.elements.size(); i++) {
                const Expr& element = tuple.elements[i];
                IrType own = resolveExpr(element);
                if (!own) return IrType{};
                // Destruction of an owned slot depends on the argument of this call.
                if (irIs<IrTypeAny>(own) || namesTypeParameter(own)) noteComputed();
                result.elements.push_back(expected ? adoptLiteralType(element, own, expected->elements[i]) : own);
                // A literal may borrow a place implicitly, but an expectation
                // cannot turn a fresh value into a place with an owner.
                const RefKind* wanted = expected ? expected->lent.get((int32_t)i) : nullptr;
                const ExprIsolated* written = as<ExprIsolated>(element);
                const TypeRefReference* lent = lentIfThere(element);
                if (wanted) {
                    if (!canLendTuplePart(element, *wanted)) {
                        errors.push_back("line " + str(lineOf(element)) + ": tuple part ." + str((int32_t)i) + " of " + shown(contextual) +
                                         " must borrow a stable place or a value a call lends");
                    }
                    result.lent.set((int32_t)i, *wanted);
                } else if (written && isBorrow(written->op)) {
                    result.lent.set((int32_t)i, written->op == OwnershipOp::BORROW ? RefKind::MUTABLE : RefKind::BORROWED);
                } else if (lent && ((!expected && lent->kind == RefKind::MUTABLE) || !copiedByValue(own))) {
                    result.lent.set((int32_t)i, lent->kind);
                }
            }
            IrType type = make(arena, std::move(result));
            // Lowering needs the same borrowed positions even without an annotation.
            if (!expected && !irCast<IrTypeTuple>(type).lent.empty()) tuple.contextualType = typeRefOf(arena, type);
            return type;
        }
        case ExprKind::VariantLit: {
            std::vector<IrType> types;
            for (const Expr& element : cast<ExprVariantLit>(expr).elements) {
                IrType type = resolveExpr(element);
                if (!type) return IrType{};
                types.push_back(type);
            }
            return make(arena, IrTypeVariant{std::move(types)});
        }
        case ExprKind::TupleAccess: {
            const ExprTupleAccess& access = cast<ExprTupleAccess>(expr);
            IrType targetType = resolveExpr(access.target);
            if (!targetType) return IrType{};
            if (const IrTypeTuple* tuple = irAs<IrTypeTuple>(targetType)) {
                return tuplePart(expr, *tuple, access.index);
            }
            if (const IrTypeNamed* named = irAs<IrTypeNamed>(targetType)) {
                // Nominal tuple pack (`__Tuple_<types>`): `.0`/`.1` access a
                // numeric-named field, permitted via `@EnforceNumFields`.
                const StructType* structType = table.lookupStruct(named->name);
                const StructField* field = structType ? structType->field(str(access.index)) : nullptr;
                if (field) return field->type;
                errors.push_back("line " + str(access.line) + ": cannot use '." + str(access.index) + "' on " + toString(targetType) +
                                 " (no such field)");
                return IrType{};
            }
            errors.push_back("line " + str(access.line) + ": cannot use '." + str(access.index) + "' on " + toString(targetType) +
                             " (not a tuple)");
            return IrType{};
        }
        case ExprKind::CatchExpr: {
            const ExprCatchExpr& c = cast<ExprCatchExpr>(expr);
            IrType t1;
            withFailures(Failures::HANDLED, [&] { t1 = resolveExpr(c.expr); });
            if (!t1) return IrType{};
            if (!irEquals(t1, IrTypes::nothing())) seedExpectedValue(c.fallback, t1);
            IrType t2 = resolveExpr(c.fallback);
            if (!t2) return IrType{};
            return joinExpressionTypes(t1, t2, c.line, "catch");
        }
        case ExprKind::TryPropagate: {
            const ExprTryPropagate& attempt = cast<ExprTryPropagate>(expr);
            IrType type = resolveExpr(attempt.expr);
            if (type) checkPassesOn(attempt);
            return type;
        }
        case ExprKind::Seal: {
            const ExprSeal& seal = cast<ExprSeal>(expr);
            // A seal is a rule about *applications* of a decorator, so it has
            // nothing to govern anywhere else - allowing it there would read as
            // a promise the compiler never checks.
            if (!inDecoratorFieldDefault) {
                errors.push_back("line " + str(seal.line) +
                                 ": 'seal' marks a decorator field default that an application may not override, so it belongs on a branch "
                                 "of an 'annot' field's default and nowhere else");
            }
            return resolveExpr(seal.value);
        }
        case ExprKind::IfExpr: {
            const ExprIfExpr& branch = cast<ExprIfExpr>(expr);
            IrType conditionType = resolveExpr(branch.condition);
            if (!conditionType) return IrType{};
            if (!irEquals(conditionType, IrTypes::boolean())) {
                errors.push_back("line " + str(branch.line) + ": if condition must be Bool, got " + toString(conditionType));
            }
            if (!branch.cases.empty()) checkCases(branch);
            // Only one of the two is worked out: each may give away what the other does, or reads.
            IrType t1;
            Branch first = narrowing(branch.condition, true,
                                     [&] { return inBranch([&] { t1 = resolveExpr(branch.thenExpr); }, table.scopeDepth()); });
            if (!t1) return IrType{};
            IrType t2;
            Branch second = narrowing(branch.condition, false,
                                      [&] { return inBranch([&] { t2 = resolveExpr(branch.elseExpr); }, table.scopeDepth()); });
            if (!t2) return IrType{};
            goOnFrom({first, second}, true);
            // A literal branch states no width: it reads at the other branch's,
            // so `if first { 0 } else { distance }` is a Double.
            IrType then = literalAdopting(branch.thenExpr, t1, t2);
            IrType otherwise = literalAdopting(branch.elseExpr, t2, t1);
            // `fin limit: Long? = if n > 0 then 5 else null`: a literal is read at what the optional holds.
            if (auto found = expectedBranchTypes.find(&branch); found != expectedBranchTypes.end()) {
                const IrTypeNullable* optional = irAs<IrTypeNullable>(found->second);
                if (optional && IrTypes::isNumeric(optional->inner)) {
                    then = adoptLiteralType(branch.thenExpr, then, optional->inner);
                    otherwise = adoptLiteralType(branch.elseExpr, otherwise, optional->inner);
                }
            }
            return joinBranches(branch, then, otherwise);
        }
        case ExprKind::NamedArg: return resolveExpr(cast<ExprNamedArg>(expr).value);
        case ExprKind::MapLit: return resolveMapLiteral(cast<ExprMapLit>(expr));
        case ExprKind::Alloc: {
            const ExprAlloc& alloc = cast<ExprAlloc>(expr);
            IrType inner = resolveExpr(allocatedConstruction(arena, table, alloc.value));
            if (!inner) return IrType{};
            // The block owns what is put in it, as a field does. A named array's elements are read into it, and the array stays.
            if (!irIs<IrTypeArray>(inner) || is<ExprArrayLiteral>(alloc.value)) checkByValueTransfer(alloc.value, inner, alloc.line, true);
            // alloc [a, b, c] -> pointer to the element type (buffer), not pointer to array.
            const IrTypeArray* array = irAs<IrTypeArray>(inner);
            IrType pointee = array ? array->element : inner;
            return make(arena, IrTypePointer{pointee, alloc.mutable_});
        }
        case ExprKind::Deref: {
            const auto& deref = cast<ExprDeref>(expr);
            IrType target = resolveExpr(deref.target);
            if (!target) return IrType{};
            if (const IrTypePointer* pointer = irAs<IrTypePointer>(target)) return pointer->inner;
            // The one-character prefix * reads a raw pointer. A dotted
            // dereference can also be the member of a smart pointer.
            if (const auto* named = irAs<IrTypeNamed>(target); named && deref.length != 1) {
                auto mangled = table.lookupMethod(named->name, "oper.*");
                if (const auto* function = mangled ? table.lookupFunction(*mangled) : nullptr) {
                    if (lentOrNone(function->returnTypeRef)) lentResults[nodeId(expr)] = function->returnTypeRef;
                    return instantiateMember(arena, table, *named, *function).returnType;
                }
            }
            std::string message = "line " + str(deref.line) + ":" + str(deref.column) + ": cannot dereference '" + shown(target) +
                                  "' as a raw pointer";
            if (&deref == multipliedDeref && deref.length == 1) {
                message += ". There is no '**' power operator. From 'std.math', import 'pow' for an Int exponent or 'powr' for a Double exponent";
            }
            errors.push_back(std::move(message));
            return IrType{};
        }
        case ExprKind::Isolated: return resolveOwnershipOp(cast<ExprIsolated>(expr));
        case ExprKind::Await: {
            const ExprAwait& await = cast<ExprAwait>(expr);
            Expr operand = await.value;
            while (const ExprGrouping* grouping = as<ExprGrouping>(operand)) operand = grouping->expr;
            const ExprCall* outer = awaitedCall;
            awaitedCall = as<ExprCall>(operand);
            IrType t = resolveExpr(await.value);
            awaitedCall = outer;
            noteSuspension();
            if (!t) return IrType{};
            if (const IrTypeTask* task = irAs<IrTypeTask>(t)) return task->result;
            if (const IrTypeFunction* function = irAs<IrTypeFunction>(t)) return function->ret;  // legacy `await task { ... }`
            errors.push_back("line " + str(await.line) + ": await requires a task, got " + toString(t));
            return IrType{};
        }
        case ExprKind::Inject: return resolveInject(cast<ExprInject>(expr));
        case ExprKind::Spread: {
            const IrTypeArray* array = resolveSpreadArray(cast<ExprSpread>(expr));
            return array ? array->element : IrType{};
        }
        case ExprKind::Cast: {
            const ExprCast& c = cast<ExprCast>(expr);
            IrType source = resolveExpr(c.expr);
            if (!source) return IrType{};
            const TypeRefReference* reference = as<TypeRefReference>(c.targetType);
            if (reference && reference->kind == RefKind::MUTABLE &&
                !checkValueMutable(c.expr, c.line, "borrow mutably through a reference cast")) {
                return IrType{};
            }
            IrType target = resolveDeclaredType(c.targetType);
            if (!enumCastAllowed(c, source, target) || !packCastAllowed(c, source, target)) return IrType{};
            // `as*` between numbers and vectors reads the same bits as another type, so the sizes must agree.
            auto readsBits = [](const IrType& t) { return IrTypes::isNumeric(t) || irIs<IrTypeChar>(t) || irIs<IrTypeVector>(t); };
            if (c.kind == CastKind::REINTERPRET && readsBits(source) && readsBits(target)) {
                bool integers = isIntegerOrChar(source) && isIntegerOrChar(target);
                int32_t from = reinterpretBytes(source);
                int32_t to = reinterpretBytes(target);
                if (integers) {
                    from = integerBytes(source);
                    to = integerBytes(target);
                } else if (from == 0 || to == 0) {
                    errors.push_back("line " + str(c.line) + ": 'as*' does not read the bits of " + shown(from == 0 ? source : target) +
                                     " - it reinterprets integers, Float, Double, Char and SIMD vectors");
                    return IrType{};
                }
                if (from != to) {
                    errors.push_back("line " + str(c.line) + ": 'as*' requires equal sizes - " + shown(source) + " is " + str(from) +
                                     " bytes, " + shown(target) + " is " + str(to) + "\n  a bit reinterpretation cannot change a value's width");
                    return IrType{};
                }
                if (!integers && (irIs<IrTypeChar>(source) || irIs<IrTypeChar>(target))) {
                    errors.push_back("line " + str(c.line) + ": 'as*' reads a Char only as a 32-bit integer - a code point is not a real number's bits");
                    return IrType{};
                }
                return target;
            }
            // `x as String` writes what `"${x}"` does, so it takes what that takes.
            if (c.kind == CastKind::STATIC && irIs<IrTypeString>(target)) {
                if (std::optional<std::string> refusal = unshownParameter(c.expr)) {
                    errors.push_back("line " + str(c.line) + ": cannot write as text " + *refusal);
                    return IrType{};
                }
            }
            // Casting converts a value, and an optional may hold none.
            bool converts = c.kind == CastKind::STATIC || (c.kind == CastKind::REINTERPRET && readsBits(target));
            if (converts && irIs<IrTypeNullable>(source) && !irIs<IrTypeNullable>(target) && !irIs<IrTypeAny>(target) && !irIs<IrTypePointer>(target)) {
                errors.push_back("line " + str(c.line) + ": cannot cast " + shown(source) + " to " + shown(target) +
                                 (is<ExprIdentifier>(c.expr) ? " - it may be null; prove it is not with 'if … != null', give a value for null with '?" "?', or unwrap it with '.require()'"
                                                             : " - it may be null; give a value for null with '?" "?', or give it a 'fin' name and prove it is not null with 'if … != null'"));
                return IrType{};
            }
            // A vector converts lane by lane, to a vector of as many lanes.
            if (irIs<IrTypeVector>(source) || irIs<IrTypeVector>(target)) {
                const IrTypeVector* from = irAs<IrTypeVector>(source);
                const IrTypeVector* to = irAs<IrTypeVector>(target);
                if (!from || !to || from->lanes != to->lanes || c.kind != CastKind::STATIC) {
                    errors.push_back("line " + str(c.line) + ": cannot convert " + shown(source) + " to " + shown(target) +
                                     " - a vector converts lane by lane with 'as', to a vector of as many lanes, and its bits are read with 'as*'");
                    return IrType{};
                }
                return target;
            }
            // A dynamic cast (`x as? T`) may fail, so its result is `T?`.
            if (c.kind == CastKind::DYNAMIC) {
                noteTypeAsked(source);
                noteTypeAsked(target);
                rememberCheckedCast(expr, source, target);
                if (!irIs<IrTypeNullable>(target)) return make(arena, IrTypeNullable{target});
            }
            return target;
        }
        case ExprKind::IsCheck: {
            IrType asked = resolveExpr(cast<ExprIsCheck>(expr).expr);
            if (!asked) return IrType{};
            noteTypeAsked(asked);
            if (currentFuncTypeParams.contains(cast<ExprIsCheck>(expr).typeName)) noteComputed();
            return IrTypes::boolean();
        }
        case ExprKind::InlineForArgs:
            errors.push_back("line " + str(cast<ExprInlineForArgs>(expr).line) + ": 'inline for' argument was not expanded at compile time");
            return IrType{};
        case ExprKind::InCheck: {
            const ExprInCheck& check = cast<ExprInCheck>(expr);
            IrType collection = resolveExpr(check.collection);
            if (!collection) return IrType{};
            const IrTypeArray* array = irAs<IrTypeArray>(collection);
            if (array ? !resolveLookup(check.value, *array, check.line) : !resolveExpr(check.value)) return IrType{};
            return IrTypes::boolean();
        }
        case ExprKind::NullCoalesce: {
            const ExprNullCoalesce& coalesce = cast<ExprNullCoalesce>(expr);
            IrType leftType = resolveExpr(coalesce.left);
            if (!leftType) return IrType{};
            const IrTypeNullable* nullable = irAs<IrTypeNullable>(leftType);
            seedExpectedValue(coalesce.right, nullable ? nullable->inner : leftType);
            IrType rightType = resolveExpr(coalesce.right);
            if (!rightType) return IrType{};
            // A null literal contributes no possible non-null result.
            if (nullable && irIs<IrTypeNothing>(nullable->inner)) return rightType;
            if (nullable && irIs<IrTypeNullable>(rightType)) {
                if (!isCompatible(leftType, rightType)) errors.push_back("line " + str(coalesce.line) + ": incompatible optional fallback");
                return leftType;
            }
            return nullable ? nullable->inner : leftType;
        }
        case ExprKind::SafeMember: {
            const ExprSafeMember& member = cast<ExprSafeMember>(expr);
            IrType targetType = resolveExpr(member.target);
            if (!targetType) return IrType{};
            const IrTypeNullable* nullable = irAs<IrTypeNullable>(targetType);
            IrType inner = nullable ? nullable->inner : targetType;
            if ((member.name == "length" || member.name == "size") && (irIs<IrTypeArray>(inner) || irIs<IrTypeString>(inner))) {
                return make(arena, IrTypeNullable{IrTypes::intType()});
            }
            if (const IrTypeNamed* named = irAs<IrTypeNamed>(inner)) {
                const StructType* structType = table.lookupStruct(named->name);
                const StructField* field = structType ? structType->field(member.name) : nullptr;
                if (field && !canAccessMember(named->name, member.name, field->visibility)) {
                    reportInaccessible(member.line, "field", named->name, member.name, field->visibility);
                    return IrType{};
                }
                return make(arena, IrTypeNullable{field ? field->type : IrTypes::any()});
            }
            return make(arena, IrTypeNullable{IrTypes::any()});
        }
        case ExprKind::Lambda: return resolveLambda(cast<ExprLambda>(expr));
        // `a[start:stop:step]` -> the target's `slice` method return type (or Any).
        case ExprKind::Slice: {
            const ExprSlice& slice = cast<ExprSlice>(expr);
            IrType target = resolveExpr(slice.target);
            IrType start = slice.start ? resolveExpr(slice.start) : IrTypes::intType();
            if (const auto* owner = irAs<IrTypeNamed>(target); owner && start) {
                std::vector<IrType> params;
                IrType result;
                auto selected = table.lookupOperator(owner->name, "oper[:]", operandKeyOf(start), literalOperandOf(slice.start));
                if (const auto* f = selected ? table.lookupFunction(*selected) : nullptr; f && f->params.size() >= 3) {
                    auto member = instantiateMember(arena, table, *owner, *f);
                    for (size_t i = 1; i < member.params.size(); i++) params.push_back(member.params[i].second);
                    result = member.returnType;
                    rememberOperator(slice.target, *owner, *f);
                } else if (const auto* sig = table.lookupSpecMethod(owner->name, "oper[:]")) {
                    auto required = instantiateSpecMember(arena, table, *owner, *sig);
                    params = required.paramTypes;
                    result = required.returnType;
                } else if (SpecMembers::overloaded(table, owner->name, "oper[:]")) {
                    errors.push_back("line " + str(slice.line) + ": no slice of '" + shown(target) + "' takes " + shown(start));
                }
                if (params.size() >= 2) {
                    if (slice.start) subscriptArgument(slice.start, params[0], target, slice.line, "start", start);
                    if (slice.stop) subscriptArgument(slice.stop, params[1], target, slice.line, "stop");
                    if ((!slice.start || !slice.stop) && !irEquals(params[0], IrTypes::intType())) {
                        errors.push_back("line " + str(slice.line) + ": a non-Int slice requires both bounds");
                    }
                    if (slice.step && params.size() < 3) errors.push_back("line " + str(slice.line) + ": this slice takes no step");
                    if (slice.step && params.size() >= 3) subscriptArgument(slice.step, params[2], target, slice.line, "step");
                    return result;
                }
            }
            if (slice.stop) resolveExpr(slice.stop);
            if (slice.step) resolveExpr(slice.step);
            return IrTypes::any();
        }
        // Macros are expanded before type resolution; a MetaInvoke here is a bug.
        case ExprKind::MetaInvoke: {
            const ExprMetaInvoke& invoke = cast<ExprMetaInvoke>(expr);
            fail("MetaInvoke '" + invoke.name + "' reached TypeResolver at line " + str(invoke.line));
        }
        case ExprKind::None: break;
    }
    failCast("Expr");
}

IrType TypeResolver::resolveIdentifier(const ExprIdentifier& expr) {
    if (const auto* group = program ? program->importedChoices.get(expr.name) : nullptr) {
        errors.push_back("line " + str(expr.line) + ": " + group->diagnostic);
        return {};
    }
    checkNotMoved(expr.name, expr.line);
    checkHeldBorrow(expr.name, expr.line);
    checkShownStillThere(expr.name, expr.line);
    checkNotMutablyBorrowed(expr.name, expr.line);
    checkBorrowAcrossSuspension(expr.name, expr.line);
    checkCapture(expr.name, expr.line);
    const VariableSymbol* found = table.lookupVariable(expr.name);
    if (!found) {
        if (std::optional<std::string> aliased = table.throughTypeAlias(expr.name)) found = table.lookupVariable(*aliased);
    }
    // `using self { purge (keys, values) }` names its receiver once and reaches
    // into it for the rest of the form - that is the whole point of `using`,
    // and the names inside it are already qualified by the line they are
    // written on. A member it opens stands closer than a global of the same
    // name, and a parameter or local closer than either.
    const StructField* openedMember = nullptr;
    if (!found || table.isGlobalOnly(expr.name)) {
        for (auto frame = contextualValues.rbegin(); frame != contextualValues.rend() && !openedMember; ++frame) {
            if (!frame->prefersMembers) continue;
            for (const auto& value : frame->values) {
                const IrTypeNamed* named = irAs<IrTypeNamed>(value.second);
                if (!named) continue;
                const StructType* structType = table.lookupStruct(named->name);
                if (const StructField* field = structType ? structType->field(expr.name) : nullptr) {
                    openedMember = field;
                    break;
                }
            }
        }
    }
    const VariableSymbol* sym = openedMember ? nullptr : found;
    if (sym) noteRead(sym);
    if (sym && table.isGlobalOnly(expr.name) && !requireTestCaller(expr.name, expr.line)) return IrType{};
    if (!sym) {
        // Otherwise a bare name inside a member resolves to parameters and
        // locals only. A field belongs to the receiver, and reading it as
        // though it stood on its own is what let `self.offset = offset - size`
        // mean two different things by the same word on one line.
        const StructField* receiverField = nullptr;
        if (currentReceiverType) {
            const StructType* structType = table.lookupStruct(*currentReceiverType);
            receiverField = structType ? structType->field(expr.name) : nullptr;
        }
        if (openedMember) return openedMember->type;
        // `Vec3f::zero`: a receiver-free property is read by its name.
        if (const FunctionSymbol* property = staticPropertyRead(expr.name)) {
            return resolveExpr(make(arena, ExprCall{property->name, {}, expr.line, expr.column, expr.length, expr.ownerArgs}));
        }
        // Unit is both a type and the single value
        // inhabiting it. It needs no declaration in the value table: the
        // compiler supplies the singleton.
        if (expr.name == "Unit") return IrTypes::unit();
        if (receiverField) {
            errors.push_back("line " + str(expr.line) + ": '" + sourceSymbol(expr.name) + "' is a field of " + *currentReceiverType +
                             " - write 'self." + sourceSymbol(expr.name) + "'");
            return IrType{};
        }
        reportUndefined(expr.name, SemanticSymbolNamespace::VALUE, expr.line, expr.column, expr.length);
        return IrType{};
    }
    // What is wrong with the `when` that gives this one its value has been said.
    if (auto late = lateValues.find(sym); late != lateValues.end() && late->second.failed) return IrType{};
    table.semanticFacts.reference(Expr(const_cast<ExprIdentifier*>(&expr)), *sym);
    // A test proved this binding non-null here (TYPE_DIP §2.1), unless the
    // read is the optional `.require()` asks.
    const VariableSymbol* const* proven = narrowed.get(expr.name);
    if (proven && *proven == sym && std::find(unwrapReceivers.begin(), unwrapReceivers.end(), &expr) == unwrapReceivers.end()) {
        return irCast<IrTypeNullable>(sym->type).inner;
    }
    return sym->type;
}

/**
 * `inject T`: the program's one `T`, or a new one each time when its entry in
 * a graph is a `factory`. What answers is known here, so that nothing does, or
 * that several do, is said before the program runs.
 */
IrType TypeResolver::resolveInject(const ExprInject& expr) {
    IrType answered = make(arena, IrTypeNamed{expr.typeName});
    std::string at = "line " + str(expr.line) + ": ";
    std::string name = sourceSymbol(expr.typeName);
    const std::vector<Definition>& found = table.definitions.of(expr.typeName);
    if (found.empty()) {
        if (!table.isKnownType(expr.typeName)) {
            errors.push_back(at + "unknown type '" + name + "'");
            return IrType{};
        }
        // A library may leave a definition to the program that uses it.
        if (runs) {
            std::string how = table.lookupSpec(expr.typeName) ? "bind it to an entry of a graph: 'solo Pack() binds " + name + "'"
                                                              : "declare it a 'solo pack', or give a graph an entry for it: 'solo " + name + "()'";
            errors.push_back(at + "nothing answers 'inject " + name + "': " + how);
        }
        return answered;
    }
    if (found.size() > 1) {
        std::string places;
        for (const Definition& definition : found) {
            places += places.empty() ? "" : &definition == &found.back() ? " and " : ", ";
            places += "'" + sourceSymbol(definition.type) + "' in graph '" + definition.graph + "' at line " + str(definition.line);
        }
        errors.push_back(at + "'inject " + name + "' has " + str((int64_t)found.size()) + " answers: " + places);
        return answered;
    }
    const Definition& definition = found.front();
    if (!definition.missing.empty()) {
        errors.push_back(at + "nothing says what '" + name + "." + definition.missing.front() + "' is: give the field a default, or give a graph an entry " +
                         "that passes it: 'solo " + name + "(…)'");
        return answered;
    }
    if (definition.lifetime == ProviderLifetime::SCOPED) {
        errors.push_back(at + "'" + name + "' is 'scoped' in graph '" + definition.graph +
                         "', one for each active scope, and nothing opens such a scope yet: make its entry 'solo' or 'factory'");
        return answered;
    }
    if (definition.lifetime == ProviderLifetime::FACTORY) {
        return resolveExpr(make(arena, ExprCall{definition.builder, {}, expr.line, expr.column, expr.length}));
    }
    return answered;
}

const FunctionSymbol* TypeResolver::staticPropertyRead(const std::string& name) {
    if (const FunctionSymbol* property = table.staticProperty(name)) return property;
    std::optional<std::string> aliased = table.throughTypeAlias(name);
    return aliased ? table.staticProperty(*aliased) : nullptr;
}

IrType TypeResolver::resolveUpperScopeAccess(const ExprUpperScopeAccess& expr) {
    std::optional<int32_t> selectedScope = table.variableScopeIndexInUpperScope(expr.name, expr.depth);
    bool crossedLambda = selectedScope && *selectedScope != 0 &&
                         std::any_of(lambdaFrames.begin(), lambdaFrames.end(), [&](const LambdaFrame& frame) { return *selectedScope < frame.floor; });
    if (crossedLambda) {
        errors.push_back("line " + str(expr.line) + ": upper-scope access cannot bypass a lambda capture boundary; capture '" + expr.name +
                         "' after ';' and use a capture alias when it is shadowed");
        return IrType{};
    }
    const VariableSymbol* sym = table.lookupVariableInUpperScope(expr.name, expr.depth);
    if (!sym) {
        std::string colons;
        for (int32_t i = 0; i < expr.depth; i++) colons += "::";
        errors.push_back("line " + str(expr.line) + ": '" + expr.name + "' not found at scope depth " + colons);
        return IrType{};
    }
    return sym->type;
}

IrType TypeResolver::resolveUnary(const ExprUnary& expr) {
    IrType operandType = resolveExpr(expr.operand);
    if (!operandType) return IrType{};
    // A user type answers `-x`, `!x` and `~x` through the operator it declared.
    // Checked before the built-in rules, which reject any non-numeric operand
    // outright - that rejection is what made a declared unary operator dead code.
    if (const IrTypeNamed* named = irAs<IrTypeNamed>(operandType)) {
        if (std::optional<std::string> operName = unaryOverloadName(expr.op)) {
            if (std::optional<std::string> mangled = table.lookupUnaryOperator(named->name, *operName)) {
                const FunctionSymbol* function = table.lookupFunction(*mangled);
                if (!function) return operandType;
                rememberOperator(expr.operand, *named, *function);
                return instantiateMember(arena, table, *named, *function).returnType;
            }
        }
    }
    if (irIs<IrTypeVector>(operandType)) return resolveVectorUnary(expr.op, operandType, expr.line);
    if (irIs<IrTypeAny>(operandType)) noteComputed();
    switch (expr.op) {
        case TokenType::MINUS:
            // Any (an erased generic T) negates at runtime.
            if (!IrTypes::isNumeric(operandType) && !irEquals(operandType, IrTypes::any())) {
                errors.push_back("line " + str(expr.line) + ": cannot negate " + toString(operandType));
                return IrType{};
            }
            return operandType;
        case TokenType::PLUS:
            if (!IrTypes::isNumeric(operandType) && !irEquals(operandType, IrTypes::any())) {
                errors.push_back("line " + str(expr.line) + ": unary '+' requires a number, got " + toString(operandType));
                return IrType{};
            }
            return operandType;
        case TokenType::BANG:
            // An erased `T: LogicNeg` answers with its own operator's result.
            if (irIs<IrTypeAny>(operandType)) return operandType;
            if (!irEquals(operandType, IrTypes::boolean())) {
                errors.push_back("line " + str(expr.line) + ": '!' requires Bool, got " + toString(operandType));
                return IrType{};
            }
            return IrTypes::boolean();
        case TokenType::TILDE:
            if (!IrTypes::isInteger(operandType) && !irIs<IrTypeAny>(operandType)) {
                errors.push_back("line " + str(expr.line) + ": '~' requires integer, got " + toString(operandType));
                return IrType{};
            }
            return operandType;
        default:
            errors.push_back("line " + str(expr.line) + ": unknown unary op " + tokenTypeName(expr.op));
            return IrType{};
    }
}

IrType TypeResolver::resolveIncDec(const ExprIncDec& expr) {
    IrType targetType = resolveExpr(expr.target);
    if (!targetType) return IrType{};
    if (expr.op != TokenType::PLUS_PLUS && expr.op != TokenType::MINUS_MINUS) {
        errors.push_back("line " + str(expr.line) + ": invalid increment operator " + tokenTypeName(expr.op));
        return IrType{};
    }
    if (!IrTypes::isInteger(targetType) && !IrTypes::isFloat(targetType) && !irEquals(targetType, IrTypes::any())) {
        errors.push_back("line " + str(expr.line) + ": " + tokenTypeName(expr.op) + " requires a numeric target, got " + toString(targetType));
        return IrType{};
    }
    if (irIs<IrTypeAny>(targetType)) noteComputed();
    const ExprIdentifier* target = as<ExprIdentifier>(expr.target);
    const VariableSymbol* incremented = target ? table.lookupVariable(target->name) : nullptr;
    if (incremented && incremented->loopVariable) {
        errors.push_back(loopVariableWrite(incremented->name, expr.line));
        return IrType{};
    }
    if (!checkValueMutable(expr.target, expr.line, "increment or decrement")) return IrType{};
    if (!target) {
        errors.push_back("line " + str(expr.line) + ": increment expressions currently require a variable target");
        return IrType{};
    }
    return targetType;
}

IrType TypeResolver::resolveBinary(const Expr& whole) {
    const ExprBinary& expr = cast<ExprBinary>(whole);
    // `.(args) * count` builds `count` values, so the `*` joins a construction
    // to a count rather than multiplying two numbers.
    if (std::optional<std::pair<Expr, Expr>> repeated = asRepeatedConstruction(expr)) {
        if (IrType built = resolveRepeatedConstruction(repeated->first, repeated->second, expr.line)) return built;
    }
    // `fin x: Cent = 4_611_686_018_427_387_904 * 8` - literals alone, landing
    // where a width was asked for: each literal is read at it, and so is the
    // result. With no width asked for they are `Int`s, as below.
    if (isLiteralArithmetic(whole) || isRealLiteralArithmetic(whole)) {
        auto found = literalWidths.find(nodeId(whole));
        if (found != literalWidths.end()) {
            IrType width = found->second;
            seedLiteralWidth(expr.left, width);
            seedLiteralWidth(expr.right, width);
            IrType left = resolveExpr(expr.left);
            if (!left) return IrType{};
            IrType right = resolveExpr(expr.right);
            if (!right) return IrType{};
            IrType leftAt = adoptLiteralType(expr.left, left, width);
            IrType rightAt = adoptLiteralType(expr.right, right, width);
            return resolveBinaryType(expr.op, leftAt, rightAt, expr.line, expr.right, expr.left);
        }
    }
    // `c == .Red` - a comparison states the type of whichever side is written
    // as a bare `.Name`, because the other side has one. This is also how a
    // `when` expression's patterns are typed: each branch condition is an
    // equality on the scrutinee, built by the parser before this pass runs.
    bool equality = expr.op == TokenType::EQUAL_EQUAL || expr.op == TokenType::BANG_EQUAL;
    // Only the side that needs telling waits for the other, so neither is
    // resolved twice and no error is reported twice. Literal arithmetic on one
    // side is read at the other side's width (`seed * (1 << 70)`), as a lone
    // literal there would be.
    // So is a generic call only literals bind (`same(1 << 40) > total`): its result states no width either.
    bool literalLeft = (isLiteralArithmetic(expr.left) || isRealLiteralArithmetic(expr.left) || isLiteralBoundCall(expr.left)) &&
                       !isLiteralValue(expr.right) && !isLiteralBoundCall(expr.right);
    bool fromRight = equality && inferredHead(expr.left) && !inferredHead(expr.right);
    IrType leftType;
    IrType rightType;
    auto resolveRight = [&]() {
        const auto* outer = multipliedDeref;
        multipliedDeref = expr.op == TokenType::STAR ? as<ExprDeref>(expr.right) : nullptr;
        IrType type = resolveExpr(expr.right);
        multipliedDeref = outer;
        return type;
    };
    if (fromRight || literalLeft) {
        rightType = resolveRight();
        if (!rightType) return IrType{};
        if (fromRight || isLiteralBoundCall(expr.left)) {
            seedExpectedValue(expr.left, fromRight ? rightType : laneOrSelf(rightType));
        } else {
            seedLiteralWidth(expr.left, laneOrSelf(rightType));
        }
        leftType = resolveExpr(expr.left);
        if (!leftType) return IrType{};
    } else {
        leftType = resolveExpr(expr.left);
        if (!leftType) return IrType{};
        if (equality) seedExpectedValue(expr.right, leftType);
        if (!isLiteralValue(expr.left) && !isLiteralBoundCall(expr.left)) {
            if (isLiteralBoundCall(expr.right)) seedExpectedValue(expr.right, laneOrSelf(leftType));
            else seedLiteralWidth(expr.right, laneOrSelf(leftType));
        }
        // `x != null && use(x)`: the right operand runs only when the left one
        // came out as the operator needs.
        std::optional<bool> outcome = OptionalNarrowing::rightOperandOutcome(expr);
        rightType = !outcome ? resolveRight() : narrowing(expr.left, *outcome, resolveRight);
        if (!rightType) return IrType{};
    }
    if (equality && !inferredHead(expr.right) && !isExplicitVariantReference(expr.right)) {
        // Either operand can supply the other's enum type. The pre-resolution
        // seed above handles the right side. A separately typed right operand
        // can also make a qualifier on the left redundant (`FileKind.File ==
        // kind`). An explicit or inferred variant is deliberately not such an
        // anchor: suggesting both sides of `Kind.A == Kind.B` would let fix-all
        // create the ambiguous `.A == .B`.
        seedExpectedValue(expr.left, rightType);
    }
    noteRealOverWholes(whole, leftType, rightType);
    IrType leftAt = adoptLiteralType(expr.left, leftType, laneOrSelf(rightType));
    IrType rightAt = adoptLiteralType(expr.right, rightType, laneOrSelf(leftType));
    return resolveBinaryType(expr.op, leftAt, rightAt, expr.line, expr.right, expr.left);
}

IrType TypeResolver::resolveMapLiteral(ExprMapLit& expr) {
    IrType expected = expr.contextualType ? tryResolveType(expr.contextualType, expr.line) : IrType{};
    const IrTypeMap* target = irAs<IrTypeMap>(expected);
    if (expected && !irEquals(expected, IrTypes::any()) && !isUnboundTypeParam(expected) && !target) {
        return resolveEntriesFactoryLiteral(expr, expected);
    }
    IrType keyType = target ? target->key : IrType{};
    IrType valType = target ? target->value : IrType{};
    for (const auto& [k, v] : expr.entries) {
        IrType key = resolveExpr(k);
        if (!key) return IrType{};
        IrType value = resolveExpr(v);
        if (!value) return IrType{};
        if (!keyType) keyType = key;
        if (!valType) valType = value;
        if (!isCompatible(keyType, adoptLiteralType(k, key, keyType)) || !isCompatible(valType, adoptLiteralType(v, value, valType))) {
            errors.push_back("line " + str(expr.line) + ": associative literal entries must have consistent key and value types");
            return IrType{};
        }
    }
    if (!keyType || !valType) {
        errors.push_back("line " + str(expr.line) + ": cannot infer key and value types of empty associative literal");
        return IrType{};
    }
    // Nothing said what to build, so it is the standard map: GTC §8.4's
    // backing implementation, as a sequence without a context builds the
    // `Array` that table names. The compiler's structural map answers only
    // where the library is absent, as in a stage test with no standard library.
    if (IrType standardType = standardMapTarget(keyType, valType)) {
        expr.contextualType = typeRefOf(arena, standardType);
        return resolveEntriesFactoryLiteral(expr, standardType);
    }
    IrType resolved = make(arena, IrTypeMap{keyType, valType});
    expr.contextualType = typeRefOf(arena, resolved);
    return resolved;
}

}  // namespace azora
