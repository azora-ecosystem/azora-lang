// TypeResolver: : by-value
// transfers, the compiler's `clone`, conformance names, aggregate members,
// what can be shown, tuple demands, `take`/`lend`/borrows, loop rows,
// bindings, declared types, generic applications, valued enums and casts.
#include "semantic/type_resolver.h"

#include "base/collections.h"
#include "base/failure.h"
#include "base/numbers.h"
#include "base/text.h"
#include "frontend/ast_util.h"
#include "ir/mangling.h"
#include "semantic/member_types.h"
#include "semantic/optional_narrowing.h"
#include "semantic/type_function_evaluator.h"
#include "semantic/variadic_monomorphizer.h"

#include <algorithm>

namespace azora {

void TypeResolver::checkByValueTransfer(const Expr& arg, const IrType& argType, int32_t line, bool construction /*= false*/,
                                        const std::optional<std::string>& storeInto /*= std::nullopt*/,
                                        const std::optional<std::string>& bindTo /*= std::nullopt*/, bool returned /*= false*/,
                                        bool annotated /*= false*/, bool rebound /*= false*/, bool shows /*= false*/) {
    Expr value = arg;
    if (const ExprNamedArg* namedArg = as<ExprNamedArg>(arg)) {
        value = namedArg->value;
    }
    while (const ExprGrouping* grouping = as<ExprGrouping>(value)) value = grouping->expr;
    if (const ExprIsolated* written = as<ExprIsolated>(value); storeInto && !shows && written && isBorrow(written->op)) {
        errors.push_back("line " + str(line) + ": cannot assign a borrow to '" + *storeInto + "', which owns its value");
        return;
    }
    if (const auto* borrow = as<ExprIsolated>(value); borrow && isBorrow(borrow->op) && !shows && !bindTo && !returned) {
        auto param = placeTypeParam(borrow->value);
        if (param ? !typeParamBoundBy(*param, "Copy") : !copiedByValue(argType)) {
            errors.push_back("line " + str(line) + ": cannot give a borrow of '" + borrowSpelling(borrow->value) +
                             "' to an owner; pass an owned value or declare a borrowed parameter");
            return;
        }
    }
    noteErasedCase(argType);
    if (!bindTo && !returned && passingIn(value, false).temporary) {
        errors.push_back("line " + str(line) + ": cannot store a borrow of a temporary value");
        return;
    }
    // A destructor must see all its fields. A call has no binding where
    // a moved field can be restored before that destructor runs.
    const ExprIsolated* move = as<ExprIsolated>(value);
    const ExprMember* part = as<ExprMember>(move && move->op == OwnershipOp::TAKE ? move->value : value);
    if (part && !shows && !copiedByValue(argType) && (is<ExprCall>(part->target) || is<ExprMethodCall>(part->target))) {
        const TypeRefNamed* owner = as<TypeRefNamed>(callResultRef(part->target));
        if (owner && table.lookupMethod(owner->name, "dtor") && !lentBorrow(part->target)) {
            errors.push_back("line " + str(line) + ": cannot move '" + part->name + "' out of a temporary with a destructor");
            return;
        }
    }
    // The arm taken is what the place receives, so each arm of
    // `if c then a else b` - and of a `when`, which is a chain of them - is
    // judged as if it were written there alone, at its own type.
    if (is<ExprIfExpr>(value)) {
        noteErasedCopy(argType);
        for (const auto& [branch, type] : typedBranches(value, argType)) {
            checkByValueTransfer(branch, type, line, construction, storeInto, bindTo, returned, annotated, rebound, shows);
        }
        return;
    }
    // `a ?? b` and `a catch b` give one of two values, each judged as an arm is.
    const ExprNullCoalesce* coalesce = as<ExprNullCoalesce>(value);
    const ExprCatchExpr* caught = as<ExprCatchExpr>(value);
    if (coalesce || caught) {
        noteErasedCopy(argType);
        std::vector<Expr> sides = coalesce ? std::vector<Expr>{coalesce->left, coalesce->right} : std::vector<Expr>{caught->expr, caught->fallback};
        for (const Expr& given : sides) {
            checkByValueTransfer(given, argType, line, construction, storeInto, bindTo, returned, annotated, rebound, shows);
        }
        return;
    }
    // An array literal owns its elements: they were judged with it, for one that nobody keeps owns them too, but for
    // tuples, which own the parts they are written with only where they are kept. A tuple has one owner as an array has.
    if (const ExprArrayLiteral* literal = as<ExprArrayLiteral>(value); literal && irIs<IrTypeArray>(argType)) {
        const IrTypeArray& array = irCast<IrTypeArray>(argType);
        if (array.lent || !ownedTuple(array.element)) return;
        for (const Expr& e : literal->elements) {
            if (!placeTypeParam(e)) checkByValueTransfer(e, array.element, line, true);
        }
        return;
    }
    // So has each part of a tuple literal, but for those its type says are lent.
    const ExprTupleLit* parts = as<ExprTupleLit>(value);
    const IrTypeNullable* optionalTuple = irAs<IrTypeNullable>(argType);
    if (const IrTypeTuple* tuple = parts ? irAs<IrTypeTuple>(optionalTuple ? optionalTuple->inner : argType) : nullptr) {
        if (!ownedTuple(argType) || tuple->elements.size() != parts->elements.size()) return;
        // `fin b = (a.&, 1)` holds a borrow; a declared type says so itself.
        bool named = bindTo && !annotated && !startsWith(*bindTo, "__tuple_value_");
        for (size_t i = 0; i < parts->elements.size(); i++) {
            const Expr& part = parts->elements[i];
            const IrType& type = tuple->elements[i];
            const IrTypeNamed* held = irAs<IrTypeNamed>(type);
            if (tuple->lends(i) || (held && table.lookupSpec(held->name))) continue;
            checkByValueTransfer(part, type, line, true, std::nullopt, named && !irIs<IrTypeNullable>(type) ? bindTo : std::nullopt);
        }
        return;
    }
    // An optional owns the value it holds, so it is given away as that value
    // is. Only a fixed name bound to one views it where it is: a `var` owns
    // what it holds later, so it owns what it starts with.
    const IrTypeNullable* optional = bindTo && !rebound ? nullptr : irAs<IrTypeNullable>(argType);
    const IrType& held = optional ? optional->inner : argType;
    bool aggregate = irIs<IrTypeArray>(held) || irIs<IrTypeSet>(held) || irIs<IrTypeMap>(held) || ownedTuple(argType);
    const IrTypeNamed* named = irAs<IrTypeNamed>(held);
    const StructType* pack = named ? table.lookupStruct(named->name) : nullptr;
    bool stores = construction || storeInto || bindTo;
    // Only meaningful once the capability lattice is actually in scope. A
    // program that declares its own bare `Copy` - or never imports
    // `std.traits` - has no conformances to judge against, and rejecting every
    // by-value argument on that basis would be nonsense.
    const ExprMember* member = as<ExprMember>(value);
    bool borrowedPart = (is<ExprTupleAccess>(value) || (member && toIntOrNull(member->name, 10))) && lentIfThere(value);
    if (!aggregate && !placeTypeParam(value) && !table.conformsTo("Int", "Copy") && !((stores || borrowedPart) && pack && !pack->isBridge)) return;
    std::optional<std::string> place = ownedPlaceSpelling(value);
    // `find(id)` of `func find(id: Int): Mesh&?` lends what someone else owns, when it is there.
    const TypeRefReference* lentThere = (!place || borrowedPart) && !shows && (!bindTo || rebound) ? lentIfThere(value) : nullptr;
    if (lentThere) place = lentSpelling(value);
    // One name of what a borrow shows may be given to another.
    if (!place || (shows && rootIsBorrowed(*place) && is<ExprIdentifier>(value))) return;
    // `Mesh::none` is one name, `Mesh__none`, once parsed. Nobody gives a constant away.
    const ExprIdentifier* constant = as<ExprIdentifier>(value);
    if (constant && constant->name.find("__", 1) != std::string::npos) place = replaceAll(constant->name, "__", "::");
    if (irIs<IrTypeNullable>(argType)) noteErasedCopy(argType);
    std::string shownType;
    bool clonable;
    std::optional<std::string> uncopiedParam;
    if (aggregate) {
        shownType = shown(held);
        clonable = table.isClonable(held);
    } else {
        // A type parameter is only as capable as its bounds say: without
        // `Copy` a by-value use moves it, as it moves any value that is not
        // Copy, so one `T` never ends up in two owners. Its values are erased,
        // so the parameter is read off the place's declared type.
        std::optional<std::string> typeName = placeTypeParam(value);
        if (!typeName) typeName = conformanceName(held);
        if (!typeName) return;
        if (currentFuncTypeParams.contains(*typeName)) {
            if (typeParamBoundBy(*typeName, "Copy")) return;
            // Generic code destroys no value of its type parameter, so one a property shows may be kept.
            if (lentThere && is<ExprMember>(value)) return;
            clonable = typeParamBoundBy(*typeName, "Clone");
            uncopiedParam = typeName;
        } else {
            if (table.conformsTo(*typeName, "Copy") && !keepsUncopied(held, declaredRefOf(value))) return;
            clonable = table.conformsTo(*typeName, "Clone");
        }
        shownType = *typeName;
    }
    // Every owned value can be given away, so `take` is an answer unless the
    // place is itself only a borrow; an independent copy is one when the type
    // can produce it.
    std::vector<std::string> fixes;
    // What an optional holds has members only once it is known to be there, and
    // only a fixed name is known so.
    bool mayBeNull = irIs<IrTypeNullable>(resolveExpr(value));
    std::string orNull = mayBeNull ? "?" : "";
    // `view()` of `func view(): Box&` lends a value someone else owns: it can
    // be copied or held, never given away.
    Expr lender = lentThere ? value : lendingRoot(value);
    const TypeRefReference* lent = lentThere ? lentThere : lender ? lentBorrow(lender) : nullptr;
    bool borrowedRoot = lender || rootIsBorrowed(*place) || contains(*place, "::");
    // A name that only shows a value has nothing to give; the place it shows may have.
    const VariableSymbol* shownName = is<ExprIdentifier>(value) ? table.lookupVariable(*place) : nullptr;
    std::string owner = shownName && shownName->shownPlace ? *shownName->shownPlace : *place;
    std::string root = substringBefore(substringBefore(owner, "."), "[");
    if (!borrowedRoot || (owner != *place && !contains(owner, "(") && table.lookupVariable(root) && !rootIsBorrowed(root))) {
        fixes.push_back("transfer ownership with 'take " + owner + "'");
    }
    if (clonable && mayBeNull) {
        const VariableSymbol* variable = table.lookupVariable(*place);
        bool fixed = variable && OptionalNarrowing::narrowable(variable);
        std::string name = fixed ? *place : "held";
        fixes.push_back((fixed ? "" : "name it with 'fin held = " + *place + "' and ") + "create an independent value with 'if " + name + " != null then " + name +
                        ".clone() else null'");
    } else if (clonable) {
        fixes.push_back("create an independent value with '" + *place + ".clone()'");
    }
    if (returned) {
        // Only what the caller lent outlives the call, so only a place rooted
        // in a borrow can be handed back as one.
        if (lender) {
            fixes.push_back("return the borrow by declaring the result '" + shownType + "&" + orNull + "'");
        } else if (borrowedRoot && rootIsBorrowed(root)) {
            fixes.push_back("return a borrow by declaring the result '" + shownType + "&|" + root + "|" + orNull + "'");
        }
    } else if (bindTo && rebound && mayBeNull) {
        if (optional) fixes.push_back("declare it '" + *bindTo + ": " + shownType + (lentThere && lentThere->kind == RefKind::MUTABLE ? "!" : "&") + "?' to see it where it is");
    } else if (bindTo && lender && !lentThere && !lentBorrow(value)) {
        // A part of what a call lends: the part is what is borrowed.
        fixes.push_back("borrow it with '" + *place + (lent->kind == RefKind::MUTABLE ? ".!'" : ".&'"));
    } else if (bindTo && lender) {
        // A borrow is never rebound: only the fixed names hold one, and a
        // declared type that owns its value has to become the borrow's.
        if (annotated && lent->kind == RefKind::MUTABLE) {
            fixes.push_back("hold the borrow it lends with 'let " + *bindTo + ": " + shownType + "!'");
        } else if (annotated) {
            fixes.push_back("hold the borrow it lends with 'fin " + *bindTo + ": " + shownType + "&' or 'let " + *bindTo + ": " + shownType + "&'");
        } else if (lent->kind == RefKind::MUTABLE) {
            fixes.push_back("hold the borrow it lends with 'let " + *bindTo + "'");
        } else {
            fixes.push_back("hold the borrow it lends with 'fin " + *bindTo + "' or 'let " + *bindTo + "'");
        }
    } else if (bindTo && !mayBeNull) {
        fixes.push_back("borrow it with '" + (constant ? *place : borrowSpelling(value)) + ".&'");
    } else if (construction && isInstance(value)) {
        fixes.push_back("keep it in a field declared '" + shownType + "&'");
    } else if (!construction && !storeInto && !bindTo) {
        fixes.push_back("declare the parameter '" + shownType + "&" + orNull + "' to borrow it");
    }
    if (fixes.empty()) fixes.push_back("construct an independent value");
    if (uncopiedParam) fixes.push_back("require 'where " + *uncopiedParam + ": Copy' to copy it");
    std::string action;
    if (returned) {
        action = "cannot return '" + *place + "' by ownership";
    } else if (bindTo && startsWith(*bindTo, "__tuple_value_")) {
        // The hidden local a `let (a, b) = …` reads its parts from.
        action = "cannot take '" + *place + "' apart";
    } else if (bindTo) {
        action = "cannot initialise '" + *bindTo + "' from '" + *place + "'";
    } else if (storeInto && startsWith(*storeInto, WHEN_VALUE)) {
        action = "cannot give '" + *place + "' as the value of the 'when'";
    } else if (storeInto) {
        action = "cannot store '" + *place + "' in '" + *storeInto + "'";
    } else if (construction && aggregate) {
        action = "cannot store '" + *place + "' in a constructed value";
    } else {
        action = "cannot pass '" + *place + "' by ownership";
    }
    errors.push_back("line " + str(line) + ": " + action + " - '" + shownType + "' is not Copy; " + join(fixes, ", or "));
}

/** A place is given a [type], a `T` or a `T?`, by value where `T` may be copied: only its concrete type says how. */
void TypeResolver::noteErasedCopy(const IrType& type) {
    const IrTypeNullable* optional = irAs<IrTypeNullable>(type);
    const IrType& held = optional ? optional->inner : type;
    if (!irIs<IrTypeAny>(held) && !namesTypeParameter(held)) return;
    if (std::any_of(currentFuncTypeParams.begin(), currentFuncTypeParams.end(), [&](const std::string& p) { return typeParamBoundBy(p, "Copy"); })) {
        noteComputed();
    }
}

void TypeResolver::checkArgumentTransfer(const Expr& argument, const IrType& type, const FunctionSymbol& func, int32_t parameter, int32_t line,
                                         bool construction /*= false*/) {
    if (irIs<IrTypeNullable>(type) && (size_t)parameter < func.paramTypeRefs.size()) {
        const TypeRefNullable* declared = as<TypeRefNullable>(func.paramTypeRefs[(size_t)parameter]);
        if (declared && is<TypeRefReference>(declared->inner)) return;
    }
    checkByValueTransfer(argument, type, line, construction);
}

void TypeResolver::checkReturnedPlace(const Expr& branch, const IrType& type, int32_t line) {
    Expr value = branch;
    while (const ExprGrouping* grouping = as<ExprGrouping>(value)) value = grouping->expr;
    // Returning an owned local or parameter gives it away, the way `take`
    // does; a value that stays where it is cannot be given.
    if (const ExprIdentifier* identifier = as<ExprIdentifier>(value)) {
        if (!rootIsBorrowed(identifier->name)) return;
    }
    checkByValueTransfer(value, type, line, false, std::nullopt, std::nullopt, true);
}

std::optional<std::string> TypeResolver::placeTypeParam(const Expr& value) {
    if (std::optional<std::string> param = typeParamOf(value)) return param;
    // `self.keys[i]` where `keys: K^` holds a `K`.
    if (const ExprIndex* index = as<ExprIndex>(value)) {
        const TypeRefPointer* pointer = as<TypeRefPointer>(unborrowed(declaredRefOf(index->target)));
        const TypeRefNamed* named = pointer ? as<TypeRefNamed>(unborrowed(pointer->inner)) : nullptr;
        if (named && named->args.empty() && currentFuncTypeParams.contains(named->name)) return named->name;
    }
    return std::nullopt;
}

bool TypeResolver::typeParamBoundBy(const std::string& param, const std::string& capability) {
    const Bounds::BoundSet* bounds = currentTypeParamBounds.get(param);
    if (!bounds) return false;
    return std::any_of(bounds->items.begin(), bounds->items.end(),
                       [&](const Bounds::Bound& bound) { return substringAfterLast(bound.spec, "__") == capability; });
}

IrType TypeResolver::resolveDefaultClone(const ExprMethodCall& expr) {
    IrType receiver = resolveExpr(expr.target);
    if (!receiver) return IrType{};
    std::optional<std::string> name = cloneConformanceName(receiver);
    if (!name) return IrType{};
    if (table.lookupMethod(*name, "clone")) return IrType{};
    if (const auto* named = irAs<IrTypeNamed>(receiver)) {
        auto reason = unmetCondition(*named, "Clone");
        if (!reason.empty()) {
            errors.push_back("line " + str(expr.line) + ": cannot clone " + shown(receiver) + " - " + reason);
            return receiver;
        }
    }
    // An aggregate builtin is clonable by what it holds; see isClonable.
    if (!table.conformsTo(*name, "Clone") && (irIs<IrTypeNamed>(receiver) || !table.isClonable(receiver))) return IrType{};
    return receiver;
}

bool TypeResolver::ownedTuple(const IrType& type) {
    const IrTypeNullable* nullable = irAs<IrTypeNullable>(type);
    const IrType& held = nullable ? nullable->inner : type;
    return irIs<IrTypeTuple>(held) && table.conformsTo("Int", "Copy") && !copiedByValue(held);
}

bool TypeResolver::copiedByValue(const IrType& type) {
    switch (type.kind()) {
        case IrTypeKind::Array:
        case IrTypeKind::Set:
        case IrTypeKind::Map: return false;
        case IrTypeKind::Nullable: return copiedByValue(irCast<IrTypeNullable>(type).inner);
        case IrTypeKind::Tuple: {
            const std::vector<IrType>& parts = irCast<IrTypeTuple>(type).elements;
            return std::all_of(parts.begin(), parts.end(), [&](const IrType& part) { return copiedByValue(part); });
        }
        case IrTypeKind::Named: {
            const std::string& name = irCast<IrTypeNamed>(type).name;
            if (currentFuncTypeParams.contains(name)) return typeParamBoundBy(name, "Copy");
            return table.conformsTo(name, "Copy") && !keepsUncopied(type, TypeRef{});
        }
        default: return true;
    }
}

std::optional<std::string> TypeResolver::conformanceName(const IrType& type) {
    if (const IrTypeNamed* named = irAs<IrTypeNamed>(type)) return named->name;
    // A vector conforms under its shape's name, `Float4`.
    if (const IrTypeVector* vector = irAs<IrTypeVector>(type)) return std::string(vector->name);
    for (const IrType& primitive : {IrTypes::intType(), IrTypes::uintType(), IrTypes::longType(), IrTypes::ulongType(), IrTypes::byteType(),
                                    IrTypes::ubyteType(), IrTypes::shortType(), IrTypes::ushortType(), IrTypes::floatType(), IrTypes::doubleType(),
                                    IrTypes::quad(), IrTypes::string(), IrTypes::charType(), IrTypes::boolean(), IrTypes::unit()}) {
        if (irEquals(type, primitive)) return toString(type);
    }
    return std::nullopt;
}

bool TypeResolver::declaredAggregateProperty(const IrType& type, const std::string& name) {
    if (irIs<IrTypeNamed>(type)) return false;
    std::optional<std::string> owner = cloneConformanceName(type);
    if (!owner) return false;
    std::optional<std::string> mangled = table.lookupMethod(*owner, name);
    if (!mangled) return false;
    const FunctionSymbol* function = table.lookupFunction(*mangled);
    return function && function->memberCallStyle == MemberCallStyle::PROPERTY;
}

bool TypeResolver::aggregateFieldIsUnsafe(const IrType& type, const std::string& name) {
    std::optional<std::string> owner = cloneConformanceName(type);
    if (!owner) return false;
    const StructType* structType = table.lookupStruct(*owner);
    const StructField* field = structType ? structType->field(name) : nullptr;
    return field && field->isUnsafe;
}

IrType TypeResolver::declaredAggregateMember(const IrType& type, const std::string& name) {
    // A type-scoped constant answers for every value of the type, so it is
    // reachable from a receiver of any shape - `Array` inside its own `impl`
    // is a Named receiver, and `self.size` must find it there too.
    if (const IrTypeNamed* named = irAs<IrTypeNamed>(type)) {
        const FunctionSymbol* constant = table.lookupTypeStatic(named->name, name);
        return constant ? constant->returnType : IrType{};
    }
    std::optional<std::string> owner;
    if (const IrTypeTuple* tuple = irAs<IrTypeTuple>(type)) {
        owner = tupleMemberOwner(*tuple);
    } else {
        owner = cloneConformanceName(type);
    }
    if (!owner) return IrType{};
    // A field the declaration carries (`fin size: Int` on the Array pack) is a
    // member as much as an `impl` prop is; the receiver just happens to lower
    // to a builtin type rather than a Named one.
    if (const StructType* structType = table.lookupStruct(*owner)) {
        if (const StructField* field = structType->field(name)) return field->type;
    }
    // A receiver-free constant declared on the type - `impl Array { bridge fin
    // size }` - answers for every value of it, so a value reaches it too. The
    // member is scope-mangled with the type that owns it, so the scope is asked for.
    if (const FunctionSymbol* constant = table.lookupTypeStatic(*owner, name)) return constant->returnType;
    std::optional<std::string> mangled = table.lookupMethod(*owner, name);
    if (!mangled) return IrType{};
    const FunctionSymbol* function = table.lookupFunction(*mangled);
    return function ? function->returnType : IrType{};
}

std::optional<std::string> TypeResolver::undisplayable(const IrType& type) {
    switch (type.kind()) {
        case IrTypeKind::Named: {
            const IrTypeNamed& named = irCast<IrTypeNamed>(type);
            // A range is written out as its bounds are, like an array's elements.
            if (substringAfterLast(named.name, "__") == Intrinsics::RANGE && named.args.size() == 1) return undisplayable(named.args[0]);
            const StructType* structType = table.lookupStruct(named.name);
            if (structType && !structType->isBridge && !table.conformsTo(named.name, "Display")) {
                std::string name = sourcePackTypeName(named.name);
                return "a '" + name + "' - " + name + " does not implement Display; add 'impl Display for " + name +
                       " { func &.display(formatter: Formatter!) { … } }'";
            }
            return std::nullopt;
        }
        case IrTypeKind::Array: return undisplayable(irCast<IrTypeArray>(type).element);
        case IrTypeKind::Tuple:
            for (const IrType& element : irCast<IrTypeTuple>(type).elements) {
                if (std::optional<std::string> reason = undisplayable(element)) return reason;
            }
            return std::nullopt;
        // A function value has no text: each backend would show its own
        // representation (an object, an address, a table index).
        case IrTypeKind::Function: return std::string("a function value - a function has no text; call it and show what it returns");
        default: return std::nullopt;
    }
}

std::optional<std::string> TypeResolver::unshownParameter(const Expr& expr) {
    std::function<std::optional<std::string>(const TypeRef&)> unbounded = [&](const TypeRef& ref) -> std::optional<std::string> {
        TypeRef type = unborrowed(ref);
        switch (type.kind()) {
            case TypeRefKind::Named: {
                const TypeRefNamed& named = cast<TypeRefNamed>(type);
                if (named.args.empty() && currentFuncTypeParams.contains(named.name)) {
                    const Bounds::BoundSet* bounds = currentTypeParamBounds.get(named.name);
                    bool displays = bounds && std::any_of(bounds->items.begin(), bounds->items.end(), [](const Bounds::Bound& b) {
                                        return substringAfterLast(b.spec, "__") == "Display";
                                    });
                    if (displays) return std::nullopt;
                    return named.name;
                }
                if (named.name == Intrinsics::ARRAY || substringAfterLast(named.name, "__") == Intrinsics::RANGE) {
                    for (const TypeRef& arg : named.args) {
                        if (std::optional<std::string> param = unbounded(arg)) return param;
                    }
                }
                return std::nullopt;
            }
            case TypeRefKind::Array: return unbounded(cast<TypeRefArray>(type).element);
            case TypeRefKind::Tuple:
                for (const TypeRef& element : cast<TypeRefTuple>(type).elements) {
                    if (std::optional<std::string> param = unbounded(element)) return param;
                }
                return std::nullopt;
            case TypeRefKind::Nullable: return unbounded(cast<TypeRefNullable>(type).inner);
            default: return std::nullopt;
        }
    };
    std::optional<std::string> param = unbounded(declaredRefOf(expr));
    if (!param) return std::nullopt;
    return "a '" + *param + "' - '" + *param + "' is not bounded by 'Display'; write 'where " + *param + ": Display'";
}

std::string TypeResolver::tupleMemberOwner(const IrTypeTuple& type) {
    std::vector<TypeRef> shape;
    for (const IrType& element : type.elements) shape.push_back(typeRefOf(arena, element));
    return VariadicMonomorphizer::tupleMemberOwner(shape);
}

bool TypeResolver::demandTupleMember(const IrTypeTuple& tuple, const std::string& name) {
    if (!tupleTemplateMembers.count(name)) return false;
    std::vector<TypeRef> shape;
    std::string key;
    for (const IrType& element : tuple.elements) {
        TypeRef ref = typeRefOf(arena, element);
        key += structuralKey(ref) + '\x1f';
        shape.push_back(ref);
    }
    tupleDemands.getOrPut(key, std::move(shape));
    return true;
}

std::optional<std::string> TypeResolver::cloneConformanceName(const IrType& type) {
    switch (type.kind()) {
        case IrTypeKind::Array: return std::string("Array");
        case IrTypeKind::Map: return std::string("Map");
        case IrTypeKind::Set: return std::string("Set");
        case IrTypeKind::Tuple: return std::string("Tuple");
        default: return conformanceName(type);
    }
}

std::optional<std::string> TypeResolver::lentRoot(const Expr& target) {
    if (const ExprIdentifier* id = as<ExprIdentifier>(target)) {
        return lentNames.contains(id->name) ? std::optional<std::string>(id->name) : std::nullopt;
    }
    if (const ExprMember* member = as<ExprMember>(target)) return lentRoot(member->target);
    if (const ExprIndex* index = as<ExprIndex>(target)) return lentRoot(index->target);
    if (const ExprGrouping* grouping = as<ExprGrouping>(target)) return lentRoot(grouping->expr);
    return std::nullopt;
}

IrType TypeResolver::resolveOwnershipOp(const ExprIsolated& expr) {
    IrType type = resolveExpr(expr.value);
    if (!type) return IrType{};
    if (expr.op == OwnershipOp::TAKE || expr.op == OwnershipOp::LEND) {
        checkFieldMoveAccess(expr.value, expr.op, expr.line);
        // A borrow owns nothing, so it has nothing to give away. Without this,
        // `take h` inside `func f(h: H&)` hands the caller's value to someone
        // else permanently and never tells the owner.
        if (std::optional<std::string> name = movableRootName(expr.value)) {
            std::optional<std::string> borrowed;
            if (borrowedNames.contains(*name)) {
                borrowed = "'" + *name + "' is borrowed, so this function does not own it";
            } else if (const ActiveBorrow* active = borrowHeldBy(*name)) {
                borrowed = "'" + *name + "' is a borrow of '" + active->owner + "', which owns nothing";
            } else {
                borrowed = showsOnly(*name);
            }
            if (borrowed) {
                std::string op = spelling(expr.op);
                errors.push_back("line " + str(expr.line) + ": cannot " + op + " '" + *name + "' - " + *borrowed + "; " + op +
                                 " the owner instead, or declare '" + *name + "' by ownership so there is something to give away");
                return type;
            }
        }
        if (isInstance(expr.value)) {
            errors.push_back("line " + str(expr.line) + ": cannot " + spelling(expr.op) + " '" + lentSpelling(expr.value) + "' - the program keeps its one '" +
                             sourceSymbol(cast<ExprInject>(expr.value).typeName) + "'; borrow it, or make its entry in the graph a 'factory' to own one");
            return type;
        }
        if (isLentPart(expr.value)) {
            errors.push_back("line " + str(expr.line) + ": cannot " + spelling(expr.op) + " '" + lentSpelling(expr.value) +
                             "' - it lends a borrow, which owns nothing; take what it is a part of, or give away a copy made with '.clone()'");
            return type;
        }
        // A lent parameter goes back to the caller when the call ends, so all of
        // it must still be there: lending it on brings it back, taking it, or a
        // field or an element of it, does not.
        if (expr.op == OwnershipOp::TAKE) {
            if (std::optional<std::string> lent = lentRoot(expr.value)) {
                std::string because = " - '" + *lent + "' is lent to this function, which gives it back when the call ends; ";
                if (const ExprIndex* element = as<ExprIndex>(expr.value)) {
                    std::string from = movablePath(element->target).value_or(*lent);
                    errors.push_back("line " + str(expr.line) + ": cannot take an element of '" + from + "'" + because +
                                     "borrow the element with '.&', or give away a copy of it with '.clone()'");
                } else {
                    std::string taken = movablePath(expr.value).value_or(*lent);
                    errors.push_back("line " + str(expr.line) + ": cannot take '" + taken + "'" + because + "lend it on with 'lend " + *lent +
                                     "', borrow it with '" + taken + ".&', or give away a copy with '" + taken + ".clone()'");
                }
                return type;
            }
        }
        // The owner may not be moved while borrowed: a borrow points at storage
        // the move would take away.
        bool refused = false;
        if (std::optional<std::string> owner = movableRootName(expr.value)) {
            std::vector<ActiveBorrow> live = liveBorrowsOf(*owner);
            refused = !live.empty();
            if (refused) {
                errors.push_back("line " + str(expr.line) + ": cannot take '" + *owner + "' while it is borrowed from line " + str(live.front().line) +
                                 "; the borrow would outlive the value");
            }
        }
        // What is left of a value after a part of it was taken is not what it was.
        if (expr.op == OwnershipOp::LEND || !is<ExprIdentifier>(expr.value)) noteChanged(writeRoot(expr.value), expr.line);
        // `lend` hands ownership over for the length of the call and gets it
        // back, so the binding is never left without a value to name.
        if (expr.op == OwnershipOp::TAKE) {
            recordMove(expr.value, expr.line);
            // A payload is a part of its enum, which is not whole without it.
            const std::optional<std::string> name = movableRootName(expr.value);
            const VariableSymbol* payload = name ? table.lookupVariable(*name) : nullptr;
            if (payload && payload->payloadOf) {
                markMoved(*payload->payloadOf, substringBefore(*payload->payloadOf, "."), expr.line);
                noteChanged(payload, expr.line);
            }
            if (!refused) placeChanged(ChangeKind::REPLACED, expr.value, type, "takes '" + borrowSpelling(expr.value) + "'", expr.line);
            // A field is spent on its own: `take a.db` leaves the rest of `a`
            // usable, and only `a.db` unreadable.
            if (is<ExprMember>(expr.value)) {
                if (std::optional<std::string> path = movablePath(expr.value)) {
                    checkNotMoved(*path, expr.line);
                    markMoved(*path, substringBefore(*path, "."), expr.line);
                }
            }
        }
    }
    if (isBorrow(expr.op)) {
        bool exclusive = expr.op == OwnershipOp::BORROW;
        // `val`/`fin` fix the value, so it cannot be lent out for writing.
        if (exclusive) checkValueMutable(expr.value, expr.line, "borrow mutably");
        if (std::optional<std::string> owner = movableRootName(expr.value)) {
            checkBorrowConflict(*owner, exclusive, expr.line);
            pendingBorrows.push_back(ActiveBorrow{*owner, exclusive, expr.line});
        }
    }
    return type;
}

IrType TypeResolver::loopRowType(const StmtFor& stmt, const IrType& walked) {
    if (!stmt.declaredType) return walked;
    IrType declared = tryResolveType(stmt.declaredType, stmt.line);
    if (!declared) return walked;
    if (!isCompatible(declared, walked)) {
        errors.push_back("line " + str(stmt.line) + ": '" + stmt.name + "' is declared " + toString(declared) + " but the loop walks " + toString(walked));
        return walked;
    }
    return declared;
}

void TypeResolver::resolveBinding(const std::string& name, const TypeAnnotation& typeAnn, const Expr& initializer, int32_t line, bool mutable_,
                                  bool valueMutable /*= true*/, bool hasStorageEffects /*= false*/, bool synthesized /*= false*/) {
    // A fresh binding owns a value, whatever happened to an earlier one of the
    // same name. Cleared after the initializer, so `var x = take x` still
    // reports the read.
    if (table.lookupVariableInCurrentScope(name)) {
        errors.push_back("line " + str(line) + ": '" + name + "' is already declared in this scope");
        return;
    }
    IrType declaredType;
    if (typeAnn.isExplicit()) {
        declaredType = tryResolveType(typeAnn.ref, line);
        if (!declaredType) return;
    }
    std::optional<std::vector<IrType>> savedParams = expectedLambdaParamTypes;
    std::optional<std::vector<IrType>> savedReceivers = expectedLambdaReceiverTypes;
    IrType savedCallable = expectedLambdaCallable;
    if (is<ExprLambda>(initializer)) {
        if (const IrTypeFunction* function = irAs<IrTypeFunction>(declaredType)) {
            expectedLambdaParamTypes = function->params;
            expectedLambdaReceiverTypes = function->receivers;
            expectedLambdaCallable = declaredType;
        }
    }
    // `fin c: Color = .Red` - the annotation states what the dot means, and it
    // is written right there on the binding.
    seedExpectedValue(initializer, declaredType);
    IrType initType = resolveExpr(initializer);
    if (!initType) return;
    checkIntegerLiteral(initializer, declaredType ? declaredType : initType);
    // D-7: a binding owns what it is initialised with. From a place someone
    // else owns, that takes `take`, `.clone()` or a borrow; a binding declared
    // with a borrow type (`let r: T& = x.&`) is the borrow.
    bool borrowTyped = typeAnn.isExplicit() && is<TypeRefReference>(typeAnn.ref);
    // A call that returns a borrow lends what someone else owns: `fin r = view()`
    // and `let r = view()` hold that borrow, and through a shared one nothing
    // changes. A borrow is never rebound, so `var` and `val` need a value of
    // their own. A mutable borrow is held by `let` alone - `fin` would forbid
    // the changes it is for - and is never quietly copied: whoever writes
    // `var m = counterOf(bag)` means to change the bag, or to have a copy, and
    // says which. Any name may stand for the program's one instance of a type.
    bool instance = isInstance(initializer) && !borrowTyped;
    const TypeRefReference* lent = synthesized || instance ? nullptr : lentBorrow(initializer);
    bool letBinding = !mutable_ && valueMutable;
    bool holdsLent = lent && !typeAnn.isExplicit() && (lent->kind == RefKind::MUTABLE ? letBinding : !mutable_);
    // `let (id, box) = walk.next()`: a part that is a mutable borrow is held as what a call lends is. A loop's row is
    // taken apart so too, and what it lends may be changed, as the element of a loop without a pattern may.
    const TypeRefReference* part = !typeAnn.isExplicit() && (letBinding || synthesized) && isTuplePart(initializer) ? lentIfThere(initializer) : nullptr;
    if (part && part->kind == RefKind::MUTABLE) {
        holdsLent = !synthesized;
        valueMutable = true;
    }
    if (lent && lent->kind == RefKind::MUTABLE && !typeAnn.isExplicit() && !letBinding) {
        Expr value = initializer;
        while (const ExprGrouping* grouping = as<ExprGrouping>(value)) value = grouping->expr;
        std::string spelled = lentSpelling(value);
        std::string why = mutable_ ? "a borrow is not rebound" : "'fin' would forbid changing what it borrows";
        std::string fixes = "hold it with 'let " + name + "'";
        std::optional<std::string> typeName = conformanceName(initType);
        if (table.isClonable(initType) || (typeName && table.conformsTo(*typeName, "Clone"))) {
            fixes += ", or create an independent value with '" + spelled + ".clone()'";
        }
        errors.push_back("line " + str(line) + ": '" + spelled + "' lends a mutable borrow ('" + lentTypeSpelling(value) +
                         "'), which only 'let' holds - " + why + "; " + fixes);
    } else if (!synthesized && !borrowTyped && !holdsLent && !instance) {
        // A local copy of T can own storage even when the function never
        // passes it on. Its concrete type supplies both the copy and the drop.
        noteErasedCopy(initType);
        checkByValueTransfer(initializer, initType, line, false, std::nullopt, name, false, typeAnn.isExplicit(), mutable_ && !lentOrNone(typeAnn.ref),
                             (bool)lentOrNone(typeAnn.ref));
    }
    if (borrowTyped) {
        Expr value = initializer;
        while (const ExprGrouping* grouping = as<ExprGrouping>(value)) value = grouping->expr;
        const TypeRefReference* declared = as<TypeRefReference>(typeAnn.ref);
        if ((is<ExprCall>(value) || is<ExprMethodCall>(value)) && !lent) {
            // What a call owns ends with the statement that made it.
            errors.push_back("line " + str(line) + ": " + spelling(declared->kind) +
                             " must borrow a stable variable, field, index, or dereference, or what a call lends - '" + name +
                             "' would outlive the value the call returns");
        } else if (lent && declared->kind == RefKind::MUTABLE && lent->kind != RefKind::MUTABLE) {
            errors.push_back("line " + str(line) + ": cannot hold '" + lentSpelling(value) + "' as '" + toString(typeAnn.ref) + "' - it lends a shared borrow ('" +
                             lentTypeSpelling(value) + "'), which may not be changed");
        }
    }
    expectedLambdaParamTypes = savedParams;
    expectedLambdaReceiverTypes = savedReceivers;
    expectedLambdaCallable = savedCallable;
    // Asked for while an outer binding of the same name is still the one it names.
    std::vector<HeldPlace> places = placesHeldBy(initializer, borrowTyped || holdsLent || (!typeAnn.isExplicit() && irIs<IrTypeNullable>(initType) && lendsFrom(initializer)));
    VariableSymbol symbol;
    symbol.name = name;
    symbol.mutable_ = mutable_;
    symbol.valueMutable = valueMutable;
    symbol.hasStorageEffects = hasStorageEffects;
    symbol.sharedBorrow = lent && lent->kind != RefKind::MUTABLE && (holdsLent || borrowTyped);
    if (!mutable_ && !synthesized) symbol.shownPlace = shownBy(initializer, initType);
    if (instance) symbol.shownPlace = lentSpelling(initializer);
    if (mutable_ && !borrowTyped && lentOrNone(typeAnn.ref)) checkOnlyShown(initializer, typeAnn.ref, name, line);
    if (typeAnn.isExplicit()) {
        const IrType& wanted = declaredType;
        if ((isNonNullGenericPosition(typeAnn.ref) && irIs<IrTypeNullable>(initType)) ||
            !isCompatible(wanted, adoptLiteralType(initializer, initType, wanted))) {
            errors.push_back("line " + str(line) + ": type mismatch in '" + name + "': declared " + shown(wanted) + " but initializer is " + shown(initType) +
                             conformanceNote(wanted, initType));
        }
        symbol.type = wanted;
        if (!mutable_ && irIs<IrTypeAny>(wanted)) symbol.holds = heldType(initializer, initType);
        symbol.nonNullGeneric = isNonNullGenericPosition(typeAnn.ref);
        symbol.declaredRef = typeAnn.ref;
    } else {
        symbol.type = initType;
        symbol.declaredRef = declaredRefOf(initializer);
    }
    Expr source = initializer;
    while (const ExprGrouping* grouping = as<ExprGrouping>(source)) source = grouping->expr;
    const ExprIsolated* written = as<ExprIsolated>(source);
    bool looks = borrowTyped || holdsLent || symbol.shownPlace || lentOrNone(typeAnn.ref) || (written && isBorrow(written->op));
    if (looks && written) source = written->value;
    BindingShows shows{looks ? passingIn(source, true) : Passing{}, passingIn(source, false)};
    // A borrow written in an argument lasts through the call. Only a
    // result that can hold it extends that lifetime to the binding.
    if (!pendingBorrows.empty() && !looks && places.empty() && shows.held.locals.empty() &&
        !irIs<IrTypeFunction>(symbol.type) && borrowsIn(symbol.type, symbol.declaredRef).empty()) {
        pendingBorrows.clear();
    }
    table.defineVariable(std::move(symbol));
    if (const VariableSymbol* variable = table.lookupVariable(name)) {
        if (!looks) shows.place.locals = {variable};
        bindingShows[variable] = std::move(shows);
    }
    if (irIs<IrTypeArray>(initType)) {
        if (const VariableSymbol* variable = table.lookupVariable(name)) rememberArraySize(*variable, initializer, initType);
    }
    rememberClosureBorrows(table.lookupVariable(name), initializer);
    if (const VariableSymbol* variable = table.lookupVariable(name)) table.semanticFacts.declaration(*variable, line);
    if (borrowTyped || (written && isBorrow(written->op))) {
        if (const VariableSymbol* variable = table.lookupVariable(name)) borrowBindings.push_back(variable);
    }
    placeRestored(name);
    holdBorrow(name, std::move(places));
    // `let m: User! = user.!` - the borrow now lives as long as `m` does,
    // rather than ending with the expression that made it.
    bindPendingBorrow(name);
}

void TypeResolver::bindPendingBorrow(const std::string& name) {
    if (!pendingBorrows.empty()) activeBorrows.set(table.lookupVariable(name), pendingBorrows.back());
    pendingBorrows.clear();
}

IrType TypeResolver::tryResolveType(const TypeRef& ref, int32_t line) {
    try {
        // Type params (e.g. `T`) erase to `Any` - those of the enclosing
        // function and, inside an impl method, those of the receiver struct.
        OrderedSet<std::string> tpSet = currentFuncTypeParams;
        if (currentReceiverType) {
            if (const StructType* receiver = table.lookupStruct(*currentReceiverType)) {
                for (const std::string& p : receiver->typeParams) tpSet.add(p);
            }
        }
        return resolveDeclaredType(ref, tpSet);
    } catch (const CompileFailure& failure) {
        // Every failure but a stack overflow means "cannot tell".
        if (failure.kind == FailureKind::StackOverflow) throw;
        errors.push_back("line " + str(line) + ": " + failure.message);
        return IrType{};
    }
}

IrType TypeResolver::resolveDeclaredType(const TypeRef& ref) { return resolveDeclaredType(ref, currentFuncTypeParams); }

IrType TypeResolver::resolveDeclaredType(const TypeRef& ref, const OrderedSet<std::string>& typeParams) {
    static const std::vector<TypeFunctionDecl> none;
    std::unordered_set<std::string> unresolved;
    for (const std::string& p : typeParams) unresolved.insert(p);
    TypeRef evaluated = TypeFunctionEvaluator::resolve(arena, ref, program ? program->typeFunctions : none, {}, unresolved);
    return IrTypes::resolve(arena, evaluated, typeParams);
}

bool TypeResolver::specializedLayoutHasField(const IrTypeNamed& targetType, const std::string& name) {
    const TopLevelPack* declaration = genericDeclaration(targetType.name);
    if (!declaration) return true;
    const std::vector<PackField>& fields = declaration->fields;
    if (std::none_of(fields.begin(), fields.end(), [](const PackField& f) { return (bool)f.condition; })) return true;
    if (std::none_of(fields.begin(), fields.end(), [&](const PackField& f) { return f.name == name; })) return true;
    std::optional<PackSpecializer::Key> key = packSpecializer().keyFor(*declaration, targetType);
    if (!key) return true;
    const PackSpecializer::Specialization& specialized = packSpecializer().specializeFor(*key, *declaration, targetType);
    return std::any_of(specialized.fields.begin(), specialized.fields.end(), [&](const PackField& f) { return f.name == name; });
}

void TypeResolver::validateGenericInstantiation(const TypeRef& ref, const OrderedSet<std::string>& typeParams, int32_t line /*= 0*/) {
    const TypeRefNamed* named = as<TypeRefNamed>(ref);
    if (!named || named->args.empty()) return;
    for (const TypeRef& arg : named->args) validateGenericInstantiation(arg, typeParams, line);
    const TopLevelPack* declaration = genericDeclaration(named->name);
    if (!declaration) return;
    const Expr& clause = declaration->whereClause;
    if (!clause) return;
    if (declaration->typeParams.size() != named->args.size()) return;
    ConstraintEvaluator::Bindings bindings;
    for (size_t index = 0; index < declaration->typeParams.size(); index++) {
        const TypeRef& arg = named->args[index];
        // Still abstract - the combination is not known yet. An erased argument
        // (`Any`) is a type parameter the enclosing code holds.
        if (const TypeRefNamed* argNamed = as<TypeRefNamed>(arg)) {
            if (typeParams.contains(argNamed->name) || contains(declaration->typeParams, argNamed->name) || argNamed->name == "Any") return;
        }
        std::optional<ConstraintEvaluator::Binding> binding = ConstraintEvaluator::bindingOf(arena, arg);
        if (!binding) return;
        bindings.set(declaration->typeParams[index], *binding);
    }
    std::vector<std::string> args;
    for (const TypeRef& arg : named->args) args.push_back(toString(arg));
    std::string key = named->name + "<" + join(args, ",") + ">";
    if (!validatedSpecializations.insert(key).second) return;
    ConstraintEvaluator::Outcome outcome = ConstraintEvaluator::evaluate(arena, clause, bindings, &table);
    if (outcome.kind == ConstraintEvaluator::Outcome::Kind::Violated) {
        errors.push_back("line " + str(line) + ": '" + key + "' does not satisfy its 'where' clause: " + outcome.text);
    }
}

void TypeResolver::checkEnumValues(const TopLevelEnum& item) {
    const EnumValues* values = table.lookupEnumValues(item.name);
    if (!values) return;
    std::string shownType = shown(values->type);
    std::vector<IrType> elements;
    if (const IrTypeTuple* tuple = irAs<IrTypeTuple>(values->type)) {
        elements = tuple->elements;
    } else {
        elements = {values->type};
    }
    if (!std::all_of(elements.begin(), elements.end(), [&](const IrType& t) { return writtenAsLiteral(t); })) {
        errors.push_back("line " + str(item.line) + ": enum '" + item.name + "' cannot carry '" + shownType +
                         "' values - a case's value is written as a literal, so its type is a number, Bool, Char, String or a tuple of them");
        return;
    }
    // Keyed by the joined value texts.
    OrderedMap<std::string, std::string> seen;
    for (const auto& [caseName, written] : values->cases) {
        if (written.empty()) {
            errors.push_back("line " + str(item.line) + ": case '" + caseName + "' of enum '" + item.name + "' has no value - write '" + caseName +
                             "(…)' with its '" + shownType + "'");
            continue;
        }
        if (written.size() != elements.size()) {
            errors.push_back("line " + str(lineOf(written.front())) + ": case '" + caseName + "' of enum '" + item.name + "' has " +
                             str((long long)written.size()) + " value" + (written.size() == 1 ? "" : "s") + "; '" + shownType + "' takes " +
                             str((long long)elements.size()));
            continue;
        }
        std::vector<std::optional<std::string>> key;
        for (size_t i = 0; i < written.size(); i++) {
            const Expr& value = written[i];
            const IrType& type = elements[i];
            std::optional<std::string> text = enumValueKey(value, type);
            if (!text) {
                errors.push_back("line " + str(lineOf(value)) + ": the value of case '" + caseName + "' of enum '" + item.name + "' must be a '" +
                                 shown(type) + "' literal");
            } else {
                checkIntegerLiteral(value, type);
            }
            key.push_back(text);
        }
        if (std::any_of(key.begin(), key.end(), [](const auto& k) { return !k.has_value(); })) continue;
        std::vector<std::string> texts;
        std::string joinedKey;
        for (const auto& k : key) {
            texts.push_back(*k);
            joinedKey += *k + '\x1f';
        }
        if (const std::string* same = seen.get(joinedKey)) {
            errors.push_back("line " + str(lineOf(written.front())) + ": cases '" + *same + "' and '" + caseName + "' of enum '" + item.name +
                             "' have the same value " + join(texts, ", ") + " - each case's value must be distinct");
        } else {
            seen.set(joinedKey, caseName);
        }
    }
}

bool TypeResolver::writtenAsLiteral(const IrType& type) {
    return IrTypes::isNumeric(type) || irIs<IrTypeBool>(type) || irIs<IrTypeChar>(type) || irIs<IrTypeString>(type);
}

std::optional<std::string> TypeResolver::enumValueKey(const Expr& value, const IrType& type) {
    // A literal past `Long` carries its decimal digits (`magnitude`); the
    // `Long` beside them is only the low bits.
    if (IrTypes::isInteger(type)) {
        const ExprIntLiteral* literal = as<ExprIntLiteral>(unsignedNumber(value));
        if (literal && literal->magnitude) return integerLiteralText(value);
        std::optional<int64_t> number = untypedIntLiteral(value);
        if (!number) return std::nullopt;
        return str(*number);
    }
    if (IrTypes::isFloat(type)) {
        Expr number = unsignedNumber(value);
        if (const ExprDoubleLiteral* d = as<ExprDoubleLiteral>(number)) return doubleText(d->value * numberSign(value));
        if (const ExprIntLiteral* i = as<ExprIntLiteral>(number)) return doubleText((double)i->value * numberSign(value));
        return std::nullopt;
    }
    if (irIs<IrTypeBool>(type)) {
        const ExprBoolLiteral* literal = as<ExprBoolLiteral>(value);
        if (!literal) return std::nullopt;
        return std::string(literal->value ? "true" : "false");
    }
    if (irIs<IrTypeChar>(type)) {
        const ExprCharLiteral* literal = as<ExprCharLiteral>(value);
        if (!literal) return std::nullopt;
        return "'" + str(literal->value) + "'";
    }
    if (irIs<IrTypeString>(type)) {
        const ExprStringLiteral* literal = as<ExprStringLiteral>(value);
        if (!literal) return std::nullopt;
        return "\"" + literal->value + "\"";
    }
    return std::nullopt;
}

Expr TypeResolver::unsignedNumber(const Expr& value) {
    switch (value.kind()) {
        case ExprKind::IntLiteral:
        case ExprKind::DoubleLiteral: return value;
        case ExprKind::Grouping: return unsignedNumber(cast<ExprGrouping>(value).expr);
        case ExprKind::Unary: {
            const ExprUnary& unary = cast<ExprUnary>(value);
            if (unary.op == TokenType::MINUS || unary.op == TokenType::PLUS) return unsignedNumber(unary.operand);
            return Expr{};
        }
        default: return Expr{};
    }
}

int32_t TypeResolver::numberSign(const Expr& value) {
    if (const ExprGrouping* grouping = as<ExprGrouping>(value)) return numberSign(grouping->expr);
    if (const ExprUnary* unary = as<ExprUnary>(value)) return (unary->op == TokenType::MINUS ? -1 : 1) * numberSign(unary->operand);
    return 1;
}

bool TypeResolver::enumCastAllowed(const ExprCast& expr, const IrType& source, const IrType& target) {
    std::optional<std::string> targetEnum;
    if (const IrTypeNamed* named = irAs<IrTypeNamed>(target); named && table.lookupEnum(named->name)) targetEnum = named->name;
    std::optional<std::string> sourceEnum;
    if (const IrTypeNamed* named = irAs<IrTypeNamed>(source); named && table.lookupEnum(named->name)) sourceEnum = named->name;
    if (targetEnum && targetEnum != sourceEnum) {
        const EnumValues* values = table.lookupEnumValues(*targetEnum);
        if (!values) return true;
        if (expr.kind != CastKind::DYNAMIC) {
            errors.push_back("line " + str(expr.line) + ": '" + shown(source) + "' cannot be cast to '" + *targetEnum +
                             "' with 'as' - a value may name no case; write 'as? " + *targetEnum + "', which is '" + *targetEnum + "?'");
            return false;
        }
        if (!isCompatible(values->type, adoptLiteralType(expr.expr, source, values->type))) {
            errors.push_back("line " + str(expr.line) + ": 'as? " + *targetEnum + "' finds a case by its '" + shown(values->type) + "' value, got '" +
                             shown(source) + "'");
            return false;
        }
        return true;
    }
    if (sourceEnum && sourceEnum != targetEnum && IrTypes::isNumeric(target)) {
        std::string hint = table.lookupEnumValues(*sourceEnum)
                               ? std::string("; read its value with '.value'")
                               : "; give the enum values with 'enum " + *sourceEnum + ": " + shown(target) + " { Case(value) }'";
        errors.push_back("line " + str(expr.line) + ": an enum case is not a number - '" + *sourceEnum + "' cannot be cast to '" + shown(target) + "'" +
                         hint);
        return false;
    }
    return true;
}

/**
 * `value as Pack`: a pack is built by the conversion the value's type declares
 * for it. Without one the bits would only be read as the other type, which is
 * what the compiler's own types and a pointer-sized integer (a foreign address)
 * are cast for, and never what a number or another pack is.
 */
bool TypeResolver::packCastAllowed(const ExprCast& expr, const IrType& source, const IrType& target) {
    if (expr.kind != CastKind::STATIC || !target) return true;
    auto declaredPack = [&](const IrType& type) -> const StructType* {
        const IrTypeNamed* named = irAs<IrTypeNamed>(type);
        const StructType* found = named && !table.lookupSpec(named->name) ? table.lookupStruct(named->name) : nullptr;
        return found && !found->isBridge ? found : nullptr;
    };
    const StructType* to = declaredPack(target);
    if (!to) return true;
    const StructType* from = declaredPack(source);
    if (const IrTypeNamed* seen = irAs<IrTypeNamed>(source); seen && table.lookupSpec(seen->name) && !table.castMethod(seen->name, "oper as", to->name)) {
        errors.push_back("line " + str(expr.line) + ": '" + shown(source) + "' cannot be cast to '" + shown(target) +
                         "' with 'as' - it may show another type; write 'as? " + shown(target) + "', which is '" + shown(target) + "?'");
        return false;
    }
    const IrTypeInteger* integer = irAs<IrTypeInteger>(source);
    bool address = IrTypes::isInteger(source) && (!integer || integer->bits >= 64);
    bool value = IrTypes::isNumeric(source) || irIs<IrTypeChar>(source) || irIs<IrTypeBool>(source);
    if (from ? from->name == to->name : (!value || address)) return true;
    if (table.castMethod(from ? from->name : toString(source), "oper as", to->name)) return true;
    errors.push_back("line " + str(expr.line) + ": '" + shown(source) + "' cannot be cast to '" + shown(target) +
                     "' - declare the conversion with 'impl Cast<" + shown(target) + "> for " + shown(source) + " { prop &.castValue: " +
                     shown(target) + " = … }'");
    return false;
}

}  // namespace azora
