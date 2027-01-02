// TypeResolver: : `.Name` members
// and the expected values that type them, redundant qualifiers, access
// checks, callable arguments, ctor argument binding.
#include "semantic/type_resolver.h"

#include "base/collections.h"
#include "base/failure.h"
#include "base/text.h"
#include "frontend/ast_util.h"
#include "frontend/operators.h"
#include "ir/mangling.h"
#include "semantic/member_types.h"

#include <algorithm>

namespace azora {

ExprInferredMember* TypeResolver::inferredHead(const Expr& expr) {
    Expr head = expr;
    while (true) {
        if (const ExprMethodCall* m = as<ExprMethodCall>(head)) {
            head = m->target;
        } else if (const ExprMember* m = as<ExprMember>(head)) {
            head = m->target;
        } else {
            break;
        }
    }
    return as<ExprInferredMember>(head);
}

void TypeResolver::seedInferredReceiver(const Expr& argument, const IrType& expected) {
    const IrTypeNullable* nullable = irAs<IrTypeNullable>(expected);
    IrType stated = nullable ? nullable->inner : expected;
    std::optional<std::string> owner;
    if (const IrTypeNamed* n = irAs<IrTypeNamed>(stated)) owner = n->name;
    else if (irIs<IrTypeArray>(stated)) owner = Intrinsics::ARRAY;
    if (!owner) return;
    if (ExprInferredMember* head = inferredHead(argument)) {
        table.defineInferredMember(*head, *owner);
        if (TypeRef construction = constructionTypeOf(stated)) table.defineInferredConstruction(*head, construction);
    }
}

void TypeResolver::seedExpectedValue(const Expr& expr, const IrType& expected) {
    if (!expected) return;
    recordRedundantVariantQualifier(expr, expected);
    switch (expr.kind()) {
        case ExprKind::Grouping: seedExpectedValue(cast<ExprGrouping>(expr).expr, expected); break;
        case ExprKind::IfExpr:
            expectedBranchTypes[&cast<ExprIfExpr>(expr)] = expected;
            seedExpectedValue(cast<ExprIfExpr>(expr).thenExpr, expected);
            seedExpectedValue(cast<ExprIfExpr>(expr).elseExpr, expected);
            break;
        case ExprKind::Isolated: settleWritten(expr, expected); break;
        case ExprKind::CatchExpr:
            if (cast<ExprCatchExpr>(expr).successOnly) return;
            seedExpectedValue(cast<ExprCatchExpr>(expr).expr, expected);
            seedExpectedValue(cast<ExprCatchExpr>(expr).fallback, expected);
            break;
        case ExprKind::NullCoalesce:
            seedExpectedValue(cast<ExprNullCoalesce>(expr).left, expected);
            seedExpectedValue(cast<ExprNullCoalesce>(expr).right, expected);
            break;
        // `alloc .(…)` - the expectation passes through the pointer.
        case ExprKind::Alloc: {
            const ExprAlloc& alloc = cast<ExprAlloc>(expr);
            const IrTypePointer* pointer = irAs<IrTypePointer>(expected);
            IrType pointee = pointer ? pointer->inner : expected;
            if (std::optional<std::string> owner = elementOwnerName(pointee)) {
                if (ExprInferredMember* head = inferredHead(alloc.value)) {
                    table.defineInferredMember(*head, *owner);
                    if (pointer) table.defineBufferSlots(*head, pointer->stored);
                }
            }
            // `alloc [10, 20, 30]` - the literal is the run of slots the pointer points at.
            bool slots = is<ExprArrayLiteral>(alloc.value) && pointee && !irIs<IrTypeArray>(pointee);
            seedExpectedValue(alloc.value, slots ? IrType(make(arena, IrTypeArray{pointee, std::nullopt})) : pointee);
            break;
        }
        // `.[…; count]` - the expectation belongs to the construction being repeated.
        case ExprKind::Binary: {
            const ExprBinary& binary = cast<ExprBinary>(expr);
            if (auto repeated = asRepeatedConstruction(binary)) {
                seedExpectedValue(repeated->first, expected);
            } else if (binary.op == TokenType::STAR && is<ExprInferredMember>(binary.left)) {
                // In `return .(x, y) * scale` the result still identifies the left operand.
                seedInferredReceiver(binary.left, expected);
            } else if (isLiteralArithmetic(expr) || isRealLiteralArithmetic(expr)) {
                seedLiteralWidth(expr, expected);
            } else {
                seedInferredReceiver(expr, expected);
            }
            break;
        }
        // `-(2 * 3)` - the sign is literal arithmetic too.
        case ExprKind::Unary:
            if (isLiteralArithmetic(expr) || isRealLiteralArithmetic(expr)) {
                seedLiteralWidth(expr, expected);
            } else {
                seedInferredReceiver(expr, expected);
            }
            break;
        case ExprKind::NamedArg: seedExpectedValue(cast<ExprNamedArg>(expr).value, expected); break;
        // `fin ratio: Double = same(0.1)` - the call reads its type arguments from the place it lands in.
        case ExprKind::Call:
            expectedCallResults[&cast<ExprCall>(expr)] = expected;
            seedInferredReceiver(expr, expected);
            break;
        case ExprKind::MethodCall: {
            const IrTypeNullable* optional = irAs<IrTypeNullable>(expected);
            const IrTypeNamed* held = irAs<IrTypeNamed>(optional ? optional->inner : expected);
            const ExprIdentifier* target = as<ExprIdentifier>(cast<ExprMethodCall>(expr).target);
            if (held && target && !held->args.empty() && table.lookupSlot(target->name) && table.canonicalTypeName(target->name) == held->name) {
                expectedCases[&cast<ExprMethodCall>(expr)] = IrType(const_cast<IrTypeNamed*>(held));
            }
            seedInferredReceiver(expr, expected);
            break;
        }
        case ExprKind::ArrayLiteral: {
            ExprArrayLiteral& literal = cast<ExprArrayLiteral>(expr);
            literal.contextualType = typeRefOf(arena, expected);
            if (const IrTypeArray* array = irAs<IrTypeArray>(expected)) {
                for (const Expr& e : literal.elements) seedExpectedValue(e, array->element);
            }
            break;
        }
        case ExprKind::SetLiteral:
            if (const IrTypeSet* set = irAs<IrTypeSet>(expected)) {
                for (const Expr& e : cast<ExprSetLiteral>(expr).elements) seedExpectedValue(e, set->element);
            }
            break;
        case ExprKind::MapLit: {
            ExprMapLit& literal = cast<ExprMapLit>(expr);
            literal.contextualType = typeRefOf(arena, expected);
            if (const IrTypeMap* map = irAs<IrTypeMap>(expected)) {
                for (const auto& [key, value] : literal.entries) {
                    seedExpectedValue(key, map->key);
                    seedExpectedValue(value, map->value);
                }
            }
            break;
        }
        case ExprKind::TupleLit: {
            ExprTupleLit& literal = cast<ExprTupleLit>(expr);
            const IrTypeNullable* optional = irAs<IrTypeNullable>(expected);
            IrType held = optional ? optional->inner : expected;
            const IrTypeTuple* tuple = irAs<IrTypeTuple>(held);
            if (tuple && tuple->elements.size() == literal.elements.size()) {
                literal.contextualType = typeRefOf(arena, held);
                for (size_t i = 0; i < literal.elements.size(); i++) seedExpectedValue(literal.elements[i], tuple->elements[i]);
            }
            break;
        }
        default: seedInferredReceiver(expr, expected); break;
    }
}

bool TypeResolver::isExplicitVariantReference(const Expr& expr) {
    if (const ExprMember* m = as<ExprMember>(expr)) {
        const ExprIdentifier* target = as<ExprIdentifier>(m->target);
        if (!target) return false;
        if (const std::vector<std::string>* variants = table.lookupEnum(target->name)) {
            if (contains(*variants, m->name)) return true;
        }
        if (const SlotVariants* slot = table.lookupSlot(target->name)) {
            for (const auto& [name, payload] : *slot) {
                if (name == m->name && payload.empty()) return true;
            }
        }
        return false;
    }
    if (const ExprMethodCall* m = as<ExprMethodCall>(expr)) {
        const ExprIdentifier* target = as<ExprIdentifier>(m->target);
        if (!target) return false;
        if (const SlotVariants* slot = table.lookupSlot(target->name)) {
            for (const auto& entry : *slot) {
                if (entry.first == m->name) return true;
            }
        }
        return false;
    }
    return false;
}

void TypeResolver::recordRedundantVariantQualifier(const Expr& expr, const IrType& expected) {
    std::optional<std::string> expectedOwner;
    if (const IrTypeNamed* n = irAs<IrTypeNamed>(expected)) {
        expectedOwner = n->name;
    } else if (const IrTypeNullable* nullable = irAs<IrTypeNullable>(expected)) {
        if (const IrTypeNamed* inner = irAs<IrTypeNamed>(nullable->inner)) expectedOwner = inner->name;
    }
    if (!expectedOwner) return;
    const ExprIdentifier* target = nullptr;
    std::string variant;
    bool called = false;
    if (const ExprMember* m = as<ExprMember>(expr)) {
        target = as<ExprIdentifier>(m->target);
        variant = m->name;
    } else if (const ExprMethodCall* m = as<ExprMethodCall>(expr)) {
        target = as<ExprIdentifier>(m->target);
        variant = m->name;
        called = true;
    }
    if (!target) return;
    std::string owner = table.canonicalTypeName(target->name);
    if (table.canonicalTypeName(*expectedOwner) != owner) return;
    bool valid = false;
    const SlotVariants* slot = table.lookupSlot(target->name);
    if (called) {
        if (slot) {
            for (const auto& entry : *slot) {
                if (entry.first == variant) valid = true;
            }
        }
    } else {
        const std::vector<std::string>* variants = table.lookupEnum(target->name);
        if (variants && contains(*variants, variant)) valid = true;
        if (slot) {
            for (const auto& [name, payload] : *slot) {
                if (name == variant && payload.empty()) valid = true;
            }
        }
    }
    if (!valid) return;
    SemanticRedundantVariantQualifier occurrence;
    occurrence.qualifier = sourceSymbol(target->name);
    occurrence.variant = variant;
    occurrence.line = target->line;
    occurrence.column = target->column;
    // include the member dot; the fix replaces `Type.` with `.`.
    occurrence.length = target->length + 1;
    std::string key = str(occurrence.line) + '\x1f' + str(occurrence.column) + '\x1f' + str(occurrence.length) + '\x1f' + occurrence.variant;
    redundantQualifiers.getOrPut(key, occurrence);
}

std::optional<std::string> TypeResolver::elementOwnerName(const IrType& type) {
    if (const IrTypeNamed* n = irAs<IrTypeNamed>(type)) return n->name;
    if (!type) return std::nullopt;
    std::string text = toString(type);
    if (IrTypes::isPrimitiveName(text)) return text;
    return std::nullopt;
}

IrType TypeResolver::resolveInferredMember(const ExprInferredMember& expr, const IrType& expected) {
    const IrTypeNullable* nullable = irAs<IrTypeNullable>(expected);
    IrType stated = nullable ? nullable->inner : expected;
    std::optional<std::string> owner;
    if (const IrTypeNamed* n = irAs<IrTypeNamed>(stated)) {
        owner = n->name;
    } else if (irIs<IrTypeArray>(stated)) {
        // `.()` where an `Array<T>` is expected is an `Array<T>()`.
        owner = Intrinsics::ARRAY;
    } else {
        // An annotation argument was matched to its field before this pass.
        owner = table.lookupInferredMember(expr);
    }
    // `::name(args)` - the expected type's static, else the enclosing scope's.
    if (expr.scopeCall) {
        std::optional<std::string> found = owner ? inferredStatic(*owner, expr.name) : std::nullopt;
        if (!found) return resolveExpr(Expr(expr.scopeCall));
        table.defineInferredMember(expr, *owner);
        ExprCall call;
        call.callee = *found;
        if (expr.ctorArgs) call.args = *expr.ctorArgs;
        call.line = expr.line;
        call.column = expr.column;
        call.length = expr.length;
        return resolveExpr(make(arena, std::move(call)));
    }
    // `::name` - the expected type's static value, else the enclosing scope's.
    if (expr.scopeRead) {
        std::optional<std::string> found = owner ? table.inferredStaticValue(*owner, expr.name) : std::nullopt;
        if (!found) return resolveExpr(Expr(expr.scopeRead));
        table.defineInferredMember(expr, *owner);
        return resolveExpr(make(arena, ExprIdentifier{*found, expr.line, expr.column, expr.length}));
    }
    // The arguments the position states go with the construction.
    if (TypeRef construction = constructionTypeOf(stated)) table.defineInferredConstruction(expr, construction);
    if (!owner) {
        errors.push_back("line " + str(expr.line) + ": cannot tell what '." + expr.name +
                         "' belongs to here - nothing states the type at this position, so write it: 'Type." + expr.name + "'");
        return IrType{};
    }
    // `.name` is a case of the expected type; what a pack has are statics, which are written `::name`.
    if (!expr.name.empty() && table.lookupStruct(*owner)) {
        bool called = expr.ctorArgs.has_value();
        if (called ? inferredStatic(*owner, expr.name).has_value() : table.inferredStaticValue(*owner, expr.name).has_value()) {
            errors.push_back("line " + str(expr.line) + ": '" + substringAfterLast(*owner, "__") + "' has no case '" + expr.name +
                             "', but a static member of that name: write '::" + expr.name + (called ? "(…)'" : "'"));
            return IrType{};
        }
    }
    table.defineInferredMember(expr, *owner);
    if (!expr.name.empty()) table.stability.inferred(*owner, expr.name, expr.line, expr.column);
    if (expr.ctorArgs) {
        const std::vector<Expr>& args = *expr.ctorArgs;
        // The name a type is registered under, which is not always the one it is written by.
        std::string declared = *owner;
        if (!table.lookupStruct(*owner)) {
            for (const std::string& name : table.allStructNames()) {
                if (substringAfterLast(name, "__") == *owner) {
                    declared = name;
                    break;
                }
            }
        }
        // `.(a, b)` builds the type; `.Variant(a)` builds one of its variants.
        if (expr.name.empty()) {
            std::vector<TypeRef> typeArgs;
            if (const TypeRefNamed* n = as<TypeRefNamed>(table.lookupInferredConstruction(expr))) typeArgs = n->args;
            ExprCall call;
            call.callee = declared;
            call.args = args;
            call.line = expr.line;
            call.column = expr.column;
            call.length = u16len(declared);
            call.typeArgs = std::move(typeArgs);
            ExprCall* built = make(arena, std::move(call));
            IrType result = resolveExpr(built);
            if (auto fields = borrowingFields.find(built); fields != borrowingFields.end()) borrowingFields[&expr] = fields->second;
            return result;
        }
        ExprMethodCall call;
        call.target = make(arena, ExprIdentifier{*owner, expr.line, expr.column, u16len(*owner)});
        call.name = expr.name;
        call.args = args;
        call.line = expr.line;
        call.column = expr.column;
        ExprMethodCall* built = make(arena, std::move(call));
        bool named = table.lookupSlot(*owner) != nullptr;
        if (const TypeRef known = named ? table.lookupInferredConstruction(expr) : TypeRef{}) expectedCases[built] = IrTypes::resolve(arena, known);
        IrType result = resolveExpr(built);
        if (auto fields = borrowingFields.find(built); fields != borrowingFields.end()) borrowingFields[&expr] = fields->second;
        // The code generator builds the case the arguments made it.
        if (named && built->boundResult) table.defineInferredConstruction(expr, built->boundResult);
        return result;
    }
    ExprMember member;
    member.target = make(arena, ExprIdentifier{*owner, expr.line, expr.column, u16len(*owner)});
    member.name = expr.name;
    member.line = expr.line;
    member.column = expr.column;
    member.length = expr.length;
    return resolveExpr(make(arena, std::move(member)));
}

std::optional<std::string> TypeResolver::inferredStatic(const std::string& owner, const std::string& name) { return table.inferredStatic(owner, name); }

TypeRef TypeResolver::constructionTypeOf(const IrType& type) {
    if (const IrTypeArray* array = irAs<IrTypeArray>(type)) {
        TypeRefNamed named;
        named.name = Intrinsics::ARRAY;
        named.args.push_back(typeRefOf(arena, array->element));
        if (array->size) named.args.push_back(make(arena, TypeRefConst{*array->size, std::nullopt}));
        return make(arena, std::move(named));
    }
    if (const IrTypeNamed* n = irAs<IrTypeNamed>(type)) {
        if (!n->args.empty()) return typeRefOf(arena, type);
    }
    return TypeRef{};
}

bool TypeResolver::requireReactiveCaller(const FunctionSymbol& function, int32_t line) {
    if (!function.isReactive || reactiveContext) return true;
    errors.push_back("line " + str(line) + ": reactive function '" + substringAfterLast(function.name, "__") +
                     "' can only be called from a 'react func' or 'react async func'");
    return false;
}

IrType TypeResolver::substituteFieldType(const StructType& structType, const std::string& fieldName, const IrTypeNamed& referring,
                                         const IrType& declared) {
    const StructField* field = structType.field(fieldName);
    return field ? instantiateField(arena, structType, referring, *field) : declared;
}

/**
 * What [field] of a value of [owner] holds, [owner] being an instance of
 * [structType]: its declared type where generic code around it knows the
 * arguments only as type parameters.
 */
IrType TypeResolver::fieldTypeIn(const StructType& structType, const IrTypeNamed& owner, const StructField& field) {
    if (owner.args.size() != structType.typeParams.size() || owner.args.empty()) return field.type;
    IrType instantiated = instantiateField(arena, structType, owner, field);
    return instantiated && !namesTypeParameter(instantiated) ? instantiated : field.type;
}

bool TypeResolver::canAccessMember(const std::string& ownerType, const std::string& name, const Visibility& visibility) {
    // A leading underscore keeps a member inside the module that declares the type.
    if (startsWith(name, "_")) return currentReceiverType == ownerType && inOwningModule(ownerType);
    if (visibility.reach == Reach::CONFINED) return currentReceiverType == ownerType;
    return true;
}

bool TypeResolver::inOwningModule(const std::string& ownerType) {
    auto found = packModules.find(ownerType);
    // unknown provenance: don't invent a rule
    if (found == packModules.end() || !found->second) return true;
    return found->second == currentModule;
}

void TypeResolver::reportInaccessible(int32_t line, const std::string& kind, const std::string& ownerType, const std::string& name,
                                      const Visibility& /*visibility*/) {
    std::string reason = startsWith(name, "_")
                             ? "private " + kind + " '" + name + "' of " + ownerType +
                                   " - the leading underscore keeps the member inside the type and module that declare " + ownerType
                             : "confined " + kind + " '" + name + "' of " + ownerType;
    errors.push_back("line " + str(line) + ": cannot access " + reason);
}

std::optional<std::string> TypeResolver::undeclaredReturnName(const FuncDecl& decl) {
    if (!decl.returnTypeDeclared && !Operators::isMember(decl.name)) return decl.name;
    return std::nullopt;
}

Expr TypeResolver::lambdaReceiverRef(const ExprLambda& lambda, int32_t index, int32_t count) {
    std::string name = count == 1 ? "self" : lambdaReceiverName(lambda.line, lambda.column, index);
    return make(arena, ExprIdentifier{name, lambda.line, lambda.column});
}

std::optional<std::vector<std::pair<Expr, IrType>>> TypeResolver::inferredContexts(const std::vector<IrType>& expected) {
    if (expected.empty()) return std::vector<std::pair<Expr, IrType>>{};
    std::vector<std::pair<Expr, IrType>> available;
    for (auto frame = contextualValues.rbegin(); frame != contextualValues.rend(); ++frame) {
        available.insert(available.end(), frame->values.begin(), frame->values.end());
    }
    std::vector<bool> used(available.size(), false);
    std::vector<std::pair<Expr, IrType>> out;
    for (const IrType& wanted : expected) {
        std::optional<size_t> index;
        for (size_t i = 0; i < available.size(); i++) {
            if (!used[i] && isCompatible(wanted, available[i].second)) {
                index = i;
                break;
            }
        }
        if (!index) return std::nullopt;
        used[*index] = true;
        out.push_back(available[*index]);
    }
    return out;
}

IrType TypeResolver::resolveCallableArguments(const std::string& label, const IrTypeFunction& function, const std::vector<Expr>& args, int32_t line,
                                              const std::vector<IrType>& explicitReceivers /*= {}*/) {
    // The closure was written for types of its own, which the call has to pass as they are.
    auto erased = [&](const std::vector<IrType>& types) {
        return std::any_of(types.begin(), types.end(), [&](const IrType& type) { return irIs<IrTypeAny>(type) || namesTypeParameter(type); });
    };
    if (erased(function.params) || erased(function.receivers) || erased({function.ret})) noteComputed();
    if (function.variadic) {
        for (size_t index = 0; index < args.size(); index++) {
            IrType expected = index < function.params.size() ? function.params[index]
                                                              : (function.params.empty() ? IrType{} : function.params.back());
            IrType actual = resolveContextualArgument(args[index], expected);
            if (!actual) return IrType{};
            if (!function.shared.contains((int32_t)index) && !function.exclusive.contains((int32_t)index))
                checkByValueTransfer(args[index], actual, line);
        }
        return function.ret;
    }
    // A contextual receiver is not an argument.
    if (args.size() != function.params.size()) {
        std::string receiverNote = function.receivers.empty()
                                       ? ""
                                       : " - its " + str((long long)function.receivers.size()) +
                                             " contextual receiver(s) are supplied by 'with' or by a receiver call, not as arguments";
        errors.push_back("line " + str(line) + ": '" + label + "' expects " + str((long long)function.params.size()) + " argument(s), got " +
                         str((long long)args.size()) + receiverNote);
        return IrType{};
    }
    // The type of a function value says which arguments it borrows, as a named function does.
    FunctionSymbol convention;
    convention.exclusiveParams = function.exclusive;
    convention.sharedParams = function.shared;
    std::vector<CallBorrow> borrows;
    std::vector<ActiveBorrow> borrowedBefore = pendingBorrows;
    for (size_t i = 0; i < args.size(); i++) {
        IrType actual = resolveContextualArgument(args[i], function.params[i]);
        if (!actual) return IrType{};
        if (int32_t index = (int32_t)i; borrowsParameter(convention, index)) {
            checkNotGivenToBorrow(args[i], index, convention, label, line);
            if (function.exclusive.contains(index)) checkValueMutable(args[i], line, "borrow mutably for parameter '" + str((long long)i + 1) + "'");
            if (std::optional<CallBorrow> borrow = callBorrow(args[i], index, convention)) borrows.push_back(*borrow);
        } else {
            checkArgumentTransfer(args[i], actual, convention, index, line);
        }
        if (!isCompatible(function.params[i], adoptLiteralType(args[i], actual, function.params[i]))) {
            errors.push_back("line " + str(line) + ": arg " + str((long long)i + 1) + " of '" + label + "': expected " + shown(function.params[i]) +
                             ", got " + shown(actual));
        }
    }
    checkCallBorrowsApart(borrows, label, line, borrowedBefore);
    callChanges(borrows, label, line);
    // Receivers written at the call.
    if (!explicitReceivers.empty()) {
        if (explicitReceivers.size() != function.receivers.size()) {
            errors.push_back("line " + str(line) + ": '" + label + "' takes " + str((long long)function.receivers.size()) +
                             " contextual receiver(s), got " + str((long long)explicitReceivers.size()));
            return IrType{};
        }
        for (size_t i = 0; i < function.receivers.size(); i++) {
            if (!isCompatible(function.receivers[i], explicitReceivers[i])) {
                errors.push_back("line " + str(line) + ": receiver " + str((long long)i + 1) + " of '" + label + "': expected " +
                                 shown(function.receivers[i]) + ", got " + shown(explicitReceivers[i]));
            }
        }
        return function.ret;
    }
    if (!function.receivers.empty() && !inferredContexts(function.receivers)) {
        std::vector<std::string> names;
        for (const IrType& r : function.receivers) names.push_back(toString(r));
        errors.push_back("line " + str(line) + ": '" + label + "' requires contextual receiver(s) " + join(names, ", ") +
                         "; supply them with 'with', or write them as a receiver call");
        return IrType{};
    }
    return function.ret;
}

std::optional<std::vector<Expr>> TypeResolver::bindCtorArguments(const ExprCall& expr, const FunctionSymbol& factory) {
    size_t contextual = (size_t)std::max(0, factory.contextualParams);
    std::vector<std::string> written;
    for (size_t i = contextual; i < factory.paramNames.size(); i++) written.push_back(factory.paramNames[i]);
    if (!factory.isVariadic && expr.args.size() > written.size()) {
        errors.push_back("line " + str(expr.line) + ": '" + expr.callee + "' takes " + str((long long)written.size()) + " arguments, got " +
                         str((long long)expr.args.size()));
        return std::nullopt;
    }
    std::vector<Expr> slots(std::max(written.size(), expr.args.size()));
    // A block written after the arguments fills the trailing callable.
    std::vector<Expr> args = expr.args;
    int64_t trailingSlot = (int64_t)written.size() - 1;
    if (!args.empty() && is<ExprLambda>(args.back()) && trailingSlot >= 0) {
        size_t at = contextual + (size_t)trailingSlot;
        if (at < factory.params.size() && irIs<IrTypeFunction>(factory.params[at].second)) {
            slots[(size_t)trailingSlot] = args.back();
            args.pop_back();
        }
    }
    for (const Expr& argument : args) {
        const ExprNamedArg* named = as<ExprNamedArg>(argument);
        if (!named) continue;
        auto found = std::find(written.begin(), written.end(), named->name);
        if (found == written.end()) {
            errors.push_back("line " + str(expr.line) + ": '" + expr.callee + "' has no parameter '" + named->name + "'");
            return std::nullopt;
        }
        size_t index = (size_t)(found - written.begin());
        if (slots[index]) {
            errors.push_back("line " + str(expr.line) + ": parameter '" + named->name + "' given twice in '" + expr.callee + "'");
            return std::nullopt;
        }
        slots[index] = named->value;
    }
    size_t next = 0;
    for (const Expr& argument : args) {
        if (is<ExprNamedArg>(argument)) continue;
        while (next < slots.size() && slots[next]) next++;
        if (next >= slots.size()) {
            errors.push_back("line " + str(expr.line) + ": '" + expr.callee + "' takes " + str((long long)written.size()) + " arguments");
            return std::nullopt;
        }
        slots[next] = argument;
    }
    return slots;
}

TypeRef TypeResolver::withStatedTypeArgs(const TypeRef& ref, const OrderedMap<std::string, TypeRef>& stated) {
    if (stated.empty()) return ref;
    auto all = [&](const std::vector<TypeRef>& types) {
        std::vector<TypeRef> out;
        for (const TypeRef& t : types) out.push_back(withStatedTypeArgs(t, stated));
        return out;
    };
    switch (ref.kind()) {
        case TypeRefKind::Named: {
            const TypeRefNamed& n = cast<TypeRefNamed>(ref);
            if (const TypeRef* value = stated.get(n.name)) return *value;
            TypeRefNamed copy = n;
            copy.args = all(n.args);
            return make(arena, std::move(copy));
        }
        case TypeRefKind::Array: {
            TypeRefArray copy = cast<TypeRefArray>(ref);
            copy.element = withStatedTypeArgs(copy.element, stated);
            return make(arena, std::move(copy));
        }
        case TypeRefKind::Nullable: {
            TypeRefNullable copy = cast<TypeRefNullable>(ref);
            copy.inner = withStatedTypeArgs(copy.inner, stated);
            return make(arena, std::move(copy));
        }
        case TypeRefKind::Reference: {
            TypeRefReference copy = cast<TypeRefReference>(ref);
            copy.inner = withStatedTypeArgs(copy.inner, stated);
            return make(arena, std::move(copy));
        }
        case TypeRefKind::Pointer: {
            TypeRefPointer copy = cast<TypeRefPointer>(ref);
            copy.inner = withStatedTypeArgs(copy.inner, stated);
            return make(arena, std::move(copy));
        }
        case TypeRefKind::Function: {
            TypeRefFunction copy = cast<TypeRefFunction>(ref);
            std::vector<TypeRef> params = all(copy.params);
            TypeRef ret = withStatedTypeArgs(copy.ret, stated);
            std::vector<TypeRef> receivers = all(copy.receivers);
            copy.params = std::move(params);
            copy.ret = ret;
            copy.receivers = std::move(receivers);
            return make(arena, std::move(copy));
        }
        default: return ref;
    }
}

IrType TypeResolver::resolveContextualArgument(const Expr& argument, const IrType& expected) {
    // `.Name` takes the type it is being passed to.
    if (const ExprInferredMember* member = as<ExprInferredMember>(argument)) return resolveInferredMember(*member, expected);
    // `.().height(64.0)` - the expected type reaches past the calls to the receiver they are called on.
    seedExpectedValue(argument, expected);
    auto savedParams = expectedLambdaParamTypes;
    auto savedReceivers = expectedLambdaReceiverTypes;
    IrType savedCallable = expectedLambdaCallable;
    std::optional<CaptureMode> savedInline = inlineCallableDefault;
    const IrTypeFunction* callable = irAs<IrTypeFunction>(expected);
    if (is<ExprLambda>(argument) && callable) {
        expectedLambdaParamTypes = callable->params;
        expectedLambdaReceiverTypes = callable->receivers;
        expectedLambdaCallable = expected;
        if (callable->isInline) inlineCallableDefault = CaptureMode::MUTABLE;
    }
    Finally restore{[&] {
        expectedLambdaParamTypes = savedParams;
        expectedLambdaReceiverTypes = savedReceivers;
        expectedLambdaCallable = savedCallable;
        inlineCallableDefault = savedInline;
    }};
    IrType resolved = resolveExpr(argument);
    // The body has expanded a capture default to the bindings it selected, so escaping is checked here.
    if (callable && callable->isEscaping) checkEscapingValue(argument, "is passed to an escaping parameter");
    return resolved;
}

void TypeResolver::recordInlineTarget(const Expr& argument, const IrType& expected, const std::string& owner, const std::string& name,
                                      const std::string& function) {
    const ExprLambda* block = as<ExprLambda>(argument);
    const IrTypeFunction* callable = irAs<IrTypeFunction>(expected);
    if (block && callable && callable->isInline) table.defineInlineTarget(*block, owner, name, function);
}

bool TypeResolver::isUnboundTypeParam(const IrType& type) {
    const IrTypeNamed* named = irAs<IrTypeNamed>(type);
    if (!named || !named->args.empty()) return false;
    // A spec is a type in its own right, not a variable standing for one.
    return !table.lookupStruct(named->name) && !table.lookupEnum(named->name) && !table.lookupSpec(named->name);
}

std::optional<std::string> TypeResolver::failSetOf(const Expr& expr) {
    // `Set.Variant`, or `Set.Variant(payload)` for a `variant error` set.
    const Expr* target = nullptr;
    if (const ExprMember* m = as<ExprMember>(expr)) target = &m->target;
    else if (const ExprMethodCall* call = as<ExprMethodCall>(expr)) target = &call->target;
    if (!target) return std::nullopt;
    const ExprIdentifier* id = as<ExprIdentifier>(*target);
    if (!id) return std::nullopt;
    if (table.lookupFail(id->name)) return id->name;
    return std::nullopt;
}

}  // namespace azora
