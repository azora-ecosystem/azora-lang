// TypeResolver: generic functions that compute with their type parameters.
//
// A generic function has one body, compiled once, in which a value of `T` is a slot nobody can add or order: `a < b` needs to
// know whether the slot holds a Double, a String or a pack with an `oper<=>`. So a function that computes with a `T` is called
// through a copy of it made for the types of the call - `clamp` at `Double` is the function one would have written for Double.
// The generic body is still what was checked for the program's sake, and still what a call that knows no types reaches.
#include "semantic/type_resolver.h"

#include "base/collections.h"
#include "base/text.h"
#include "frontend/ast_util.h"
#include "ir/mangling.h"
#include "semantic/inline_expansion.h"
#include "semantic/member_types.h"
#include "semantic/typed_copy.h"
#include "semantic/variadic_monomorphizer.h"

#include <algorithm>

namespace azora {

namespace {

/** Whether [ref] says a whole type: no `_`, no `Any`, none of [params], and no borrow, which is a parameter's to state. */
bool saysAType(const TypeRef& ref, const OrderedSet<std::string>& params) {
    auto all = [&](const std::vector<TypeRef>& refs) {
        return std::all_of(refs.begin(), refs.end(), [&](const TypeRef& r) { return saysAType(r, params); });
    };
    switch (ref.kind()) {
        case TypeRefKind::Named: {
            const TypeRefNamed& named = cast<TypeRefNamed>(ref);
            return named.name != "Any" && named.name != TYPE_HOLE && !params.contains(named.name) && all(named.args);
        }
        case TypeRefKind::Array: return saysAType(cast<TypeRefArray>(ref).element, params);
        case TypeRefKind::Map: return saysAType(cast<TypeRefMap>(ref).key, params) && saysAType(cast<TypeRefMap>(ref).value, params);
        case TypeRefKind::Set: return saysAType(cast<TypeRefSet>(ref).element, params);
        case TypeRefKind::Function: {
            const TypeRefFunction& function = cast<TypeRefFunction>(ref);
            return all(function.params) && all(function.receivers) && saysAType(function.ret, params);
        }
        case TypeRefKind::Tuple: return all(cast<TypeRefTuple>(ref).elements);
        case TypeRefKind::Nullable: return saysAType(cast<TypeRefNullable>(ref).inner, params);
        case TypeRefKind::Failable: return saysAType(cast<TypeRefFailable>(ref).ok, params);
        case TypeRefKind::Pointer: return saysAType(cast<TypeRefPointer>(ref).inner, params);
        case TypeRefKind::Const: return true;
        default: return false;
    }
}

/** Whether [value] is a literal, whose type is the same wherever it is read. */
bool saysOwnType(const Expr& value) {
    return is<ExprIntLiteral>(value) || is<ExprDoubleLiteral>(value) || is<ExprStringLiteral>(value) || is<ExprBoolLiteral>(value) ||
           is<ExprCharLiteral>(value);
}

/** How many types [ref] is written around, itself included: `Box<Box<Int>>` is 3 deep. */
int32_t depthOf(const TypeRef& ref) {
    int32_t inner = 0;
    if (const TypeRefNamed* named = as<TypeRefNamed>(ref)) {
        for (const TypeRef& argument : named->args) inner = std::max(inner, depthOf(argument));
    } else if (const TypeRefArray* array = as<TypeRefArray>(ref)) {
        inner = depthOf(array->element);
    } else if (const TypeRefTuple* tuple = as<TypeRefTuple>(ref)) {
        for (const TypeRef& element : tuple->elements) inner = std::max(inner, depthOf(element));
    }
    return inner + 1;
}

/** A function that calls itself at an ever larger type would be copied forever: past this depth it keeps its one body. */
constexpr int32_t DEEPEST_TYPE = 16;

/** What tells one copy from another: what it is a copy of, and for which types. */
std::string copyKey(const std::string& callee, const std::vector<TypeRef>& arguments) { return callee + " " + MonoNames::mangle("", arguments); }

}  // namespace

/** The body being checked applies an operator to a value whose type is a type parameter's. */
void TypeResolver::noteComputed() {
    if (!checkedFunction.empty() && !currentFuncTypeParams.empty()) computingFunctions.add(checkedFunction);
}

/** The body being checked asks what a [source] is: nothing in a slot of a `T`, or in an `Any`, says so, and the call knows. */
void TypeResolver::noteTypeAsked(const IrType& source) {
    const IrTypeNullable* optional = irAs<IrTypeNullable>(source);
    const IrType& asked = optional ? optional->inner : source;
    if (!irIs<IrTypeAny>(asked) && !namesTypeParameter(asked)) return;
    noteComputed();
    if (!checkedFunction.empty() && takesAny(checkedFunction)) computingFunctions.add(checkedFunction);
}

/** Whether a parameter of [callee], a function or a member by its symbol, is an `Any`. */
bool TypeResolver::takesAny(const std::string& callee) {
    const FunctionSymbol* symbol = table.lookupFunction(callee);
    return symbol && std::any_of(symbol->paramTypeRefs.begin(), symbol->paramTypeRefs.end(), isAnyRef);
}

/** [type], the type of [value], or what [value] is known to hold when that is `Any`. */
IrType TypeResolver::heldType(const Expr& value, const IrType& type) {
    if (!irIs<IrTypeAny>(type)) return type;
    if (const ExprGrouping* grouping = as<ExprGrouping>(value)) return heldType(grouping->expr, type);
    if (const ExprIsolated* isolated = as<ExprIsolated>(value)) return heldType(isolated->value, type);
    const ExprIdentifier* id = as<ExprIdentifier>(value);
    const VariableSymbol* variable = id ? table.lookupVariable(id->name) : nullptr;
    return variable && variable->holds ? variable->holds : type;
}

/** What each `Any` that [callee], declared as [symbol], takes holds in a call given [given], of [types]: `Any` where the call does not say. */
std::vector<TypeRef> TypeResolver::heldByAnys(const std::string& symbol, const FuncDecl& callee, const std::vector<Expr>& given, const std::vector<IrType>& types) {
    std::vector<TypeRef> held;
    for (size_t i = 0; i < callee.params.size(); i++) {
        if (!isAnyRef(callee.params[i].type)) continue;
        const Expr& left = callee.params[i].defaultValue;
        bool isGiven = i < types.size() && i < given.size();
        IrType type = isGiven ? types[i] : left && saysOwnType(left) ? resolveExpr(left) : IrType{};
        type = type && isGiven ? heldType(given[i], type) : type ? type : IrTypes::any();
        TypeRef ref = typeRefOf(arena, type);
        if (!saysAType(ref, currentFuncTypeParams)) {
            passOnTypes(symbol);
            TypeRefNamed untold;
            untold.name = "Any";
            ref = make(arena, std::move(untold));
        }
        held.push_back(ref);
    }
    return held;
}

/** The function being checked answers a [result]. A closure in terms of its `T` is called as what the caller sees, so it has to be made as that. */
void TypeResolver::noteReturnedClosure(const TypeRef& result) {
    const TypeRefNullable* optional = as<TypeRefNullable>(result);
    const TypeRef& closure = optional ? optional->inner : result;
    if (is<TypeRefFunction>(closure) && mentionsOwnTypeParameter(closure, currentFuncTypeParams)) noteComputed();
}

/**
 * Remembers a call of [callee], generic at [arguments] or taking an `Any` of what is [given], of [givenTypes]: either it knows
 * the types, or its caller's own caller does.
 */
void TypeResolver::rememberGenericCall(ExprCall& call, const FuncDecl& callee, const std::vector<TypeRef>& arguments,
                                       const std::vector<Expr>& given, const std::vector<IrType>& givenTypes) {
    if (callee.body.empty() || !callee.constParams.empty()) return;
    // An inline block used in an expression can survive expansion as a closure.
    // Its indirect call needs the same concrete signature as the supplied block.
    if (callee.isInline && std::none_of(callee.params.begin(), callee.params.end(), InlineCallables::isInlineParam)) return;
    rememberTypedCall(call.typedCopy, callee.name, arguments, heldByAnys(callee.name, callee, given, givenTypes));
}

/**
 * Remembers a call on [target] of [member] of the generic type [receiver], whose own type parameters are bound to [own]; the
 * call keeps the name of its [copy]. One whose types the call does not say has the one body. An `Any` it takes of what is
 * [given], of [givenTypes], is told as a function's is.
 */
void TypeResolver::rememberMemberCall(std::optional<std::string>& copy, const Expr& target, const IrTypeNamed& receiver,
                                      const FunctionSymbol& member, const Bindings& own, const std::vector<Expr>& given,
                                      const std::vector<IrType>& givenTypes) {
    if (table.lookupSpec(receiver.name)) return;
    const std::vector<std::string> ownerParams = typeParamsOf(receiver.name);
    std::optional<GenericMember> declared = takesAny(member.name) ? declaredMember(member.name) : std::nullopt;
    if (ownerParams.empty() && member.typeParams.empty() && !declared) return;
    std::vector<TypeRef> arguments;
    const VariableSymbol* named = nullptr;
    if (const ExprIdentifier* id = as<ExprIdentifier>(target)) named = table.lookupVariable(id->name);
    const TypeRef stated = named ? named->declaredRef : TypeRef{};
    const TypeRefReference* lent = as<TypeRefReference>(stated);
    const TypeRefNamed* written = as<TypeRefNamed>(lent ? lent->inner : stated);
    for (size_t i = 0; i < ownerParams.size(); i++) {
        if (i < receiver.constArgs.size() && receiver.constArgs[i]) {
            arguments.push_back(make(arena, TypeRefConst{*receiver.constArgs[i], std::nullopt}));
        } else if (i < receiver.args.size() && receiver.args[i] && !irIs<IrTypeAny>(receiver.args[i])) {
            arguments.push_back(typeRefOf(arena, receiver.args[i]));
        } else if (written && written->name == receiver.name && i < written->args.size()) {
            arguments.push_back(written->args[i]);
        } else {
            // What generic code holds of a type of its own parameter, `self.items`, says its types only in a copy of that code.
            return passOnTypes(member.name);
        }
    }
    for (const std::string& param : member.typeParams) {
        const std::vector<TypeRef>* bound = own.get(param);
        if (!bound || bound->size() != 1 || !bound->front()) return passOnTypes(member.name);
        arguments.push_back(bound->front());
    }
    rememberTypedCall(copy, member.name, arguments,
                      declared ? heldByAnys(member.name, *declared->method, given, givenTypes) : std::vector<TypeRef>{});
}

/** Remembers a call of [callee] at [arguments], whose `Any`s hold [held]: the types it says, `Any` for those it does not. */
void TypeResolver::rememberTypedCall(std::optional<std::string>& copy, const std::string& callee, std::vector<TypeRef> arguments,
                                     const std::vector<TypeRef>& held) {
    copy = std::nullopt;
    OrderedSet<std::string> params = currentFuncTypeParams;
    if (const StructType* owner = currentReceiverType ? table.lookupStruct(*currentReceiverType) : nullptr) {
        for (const std::string& param : owner->typeParams) params.add(param);
    }
    // A descriptor for Pack<T> needs a concrete application. Inference
    // leaves a pack's arguments empty when an erased field supplied them.
    // Bind the outer function first, then resolve the inner call again.
    if (!currentFuncTypeParams.empty()) {
        for (const TypeRef& argument : arguments) {
            const TypeRefNamed* pack = as<TypeRefNamed>(argument);
            const StructType* declaration = pack ? table.lookupStruct(pack->name) : nullptr;
            if (declaration && !declaration->typeParams.empty() && (pack->args.empty() || !saysAType(argument, params))) {
                noteComputed();
                break;
            }
        }
    }
    if (arguments.empty() && std::all_of(held.begin(), held.end(), isAnyRef)) return;
    if (std::all_of(arguments.begin(), arguments.end(), [&](const TypeRef& ref) { return saysAType(ref, params); })) {
        arguments.insert(arguments.end(), held.begin(), held.end());
        genericCalls.push_back(GenericCall{&copy, callee, arguments});
    } else {
        passOnTypes(callee);
    }
}

/** The generic code being checked calls [callee] with types only a copy of that code knows. */
void TypeResolver::passOnTypes(const std::string& callee) {
    if (checkedFunction.empty() || (currentFuncTypeParams.empty() && !takesAny(checkedFunction))) return;
    genericCallers.getOrPut(callee, {}).add(checkedFunction);
}

/** The type parameters of the type called [name], which an enum or a primitive has none of. */
std::vector<std::string> TypeResolver::typeParamsOf(const std::string& name) const {
    const StructType* type = table.lookupStruct(name);
    return type ? type->typeParams : std::vector<std::string>{};
}

std::optional<TypeResolver::GenericMember> TypeResolver::declaredMember(const std::string& symbol) {
    if (!program) return std::nullopt;
    if (genericMembersOf != program) {
        genericMembers.clear();
        for (const TopLevel& item : program->items) {
            const TopLevelImpl* impl = as<TopLevelImpl>(item);
            if (!impl || impl->isBridge || table.lookupSpec(impl->typeName)) continue;
            for (const FuncDecl& method : impl->methods) {
                // A `ctor` runs in the factory of its type, and a `dtor` where any owner ends.
                if (method.name == "ctor" || method.name == "dtor" || !method.declaresReceiver) continue;
                genericMembers.emplace(memberSymbol(impl->typeName, method, false), GenericMember{impl, &method});
            }
        }
        genericMembersOf = program;
    }
    auto found = genericMembers.find(symbol);
    return found == genericMembers.end() ? std::nullopt : std::optional<GenericMember>(found->second);
}

/** Remembers a use of the operator [member] of [receiver]. Lowering finds its copy by the types of what it is applied to. */
void TypeResolver::rememberOperator(const Expr& target, const IrTypeNamed& receiver, const FunctionSymbol& member) {
    operatorCopies.push_back(std::nullopt);
    rememberMemberCall(operatorCopies.back(), target, receiver, member, {});
}

/** The name of the copy [request] is to call, declared but not checked yet; none where what it calls cannot be copied. */
std::optional<std::string> TypeResolver::makeTypedCopy(const GenericCall& request) {
    if (refusedCopies.contains(copyKey(request.callee, request.arguments))) return std::nullopt;
    if (const FuncDecl* written = declaredFunction(request.callee)) {
        const FunctionSymbol* symbol = table.lookupFunction(written->name);
        if (!symbol) return std::nullopt;
        std::string name = MonoNames::mangle(request.callee, request.arguments);
        if (table.lookupFunction(name)) return name;
        TypedCopy copy = typedCopy(arena, *written, *symbol, name, request.arguments, program->typeFunctions);
        table.defineFunction(std::move(copy.symbol));
        typedCopies.push_back(make(arena, TopLevelFunc{std::move(copy.decl)}));
        return name;
    }
    std::optional<GenericMember> member = declaredMember(request.callee);
    if (!member || member->method->isInline || member->method->body.empty() || member->method->variadicParam) return std::nullopt;
    const std::string& owner = member->item->typeName;
    const FunctionSymbol* symbol = table.lookupFunction(request.callee);
    if (!symbol) return std::nullopt;
    std::string name = MonoNames::mangle(member->method->name, request.arguments);
    if (table.lookupMethod(owner, name)) return name;
    TypedCopy copy = typedMember(arena, *member->method, *symbol, owner, typeParamsOf(owner), name, request.arguments, program->typeFunctions);
    table.defineMethod(owner, name, copy.symbol.name);
    table.defineFunction(std::move(copy.symbol));
    TopLevelImpl item = *member->item;
    // It is no member of a spec's: what the spec asks for is the one it copies.
    item.traitName = std::nullopt;
    item.traitArgs.clear();
    item.assocBindings = {};
    item.methods.clear();
    item.methods.push_back(std::move(copy.decl));
    typedCopies.push_back(make(arena, std::move(item)));
    return name;
}

/**
 * Gives each remembered call of a function that computes with its type parameters - or passes them to one that does - a copy of
 * the function for its types, and checks the copy, whose own calls ask for copies in turn. Run once the program has no errors;
 * answers what is wrong with a copy, as `a < b` is at a type without an order.
 */
std::vector<std::string> TypeResolver::makeTypedCopies() {
    errors.clear();
    struct Settling {
        SymbolTable& table;
        ~Settling() { table.settleDefaults(); }
    } settling{table};
    std::vector<std::string> computing(computingFunctions.begin(), computingFunctions.end());
    for (size_t i = 0; i < computing.size(); i++) {
        const OrderedSet<std::string>* callers = genericCallers.get(computing[i]);
        if (!callers) continue;
        for (const std::string& caller : *callers) {
            if (computingFunctions.add(caller)) computing.push_back(caller);
        }
    }
    if (computingFunctions.empty()) return {};
    table.copiedFunctions = computingFunctions;
    // What a copy resolves to is the compiler's own business: no tool hears of it.
    bool recording = std::exchange(table.semanticFacts.enabled, false);
    StabilityRecorder::Owner stability = std::exchange(table.stability.owner, std::nullopt);
    OrderedMap<std::string, SemanticRedundantVariantQualifier> qualifiers = redundantQualifiers;
    for (size_t i = 0; i < genericCalls.size(); i++) {
        GenericCall request = genericCalls[i];
        if (!computingFunctions.contains(request.callee)) continue;
        if (std::any_of(request.arguments.begin(), request.arguments.end(), [](const TypeRef& ref) { return depthOf(ref) > DEEPEST_TYPE; })) continue;
        size_t copies = typedCopies.size();
        std::optional<std::string> name = makeTypedCopy(request);
        if (!name) continue;
        *request.copy = name;
        if (typedCopies.size() == copies) continue;
        size_t before = errors.size();
        bool savedMixes = std::exchange(mixesBuffers, false);
        const TopLevel copy = typedCopies.back();
        std::vector<std::string> params;
        if (const TopLevelFunc* function = as<TopLevelFunc>(copy)) {
            params = toldParams(*declaredFunction(request.callee));
            asDeclared(*name, [&] { resolveFunction(function->decl); });
        } else {
            const TopLevelImpl& item = cast<TopLevelImpl>(copy);
            const FuncDecl& written = *declaredMember(request.callee)->method;
            params = typeParamsOf(item.typeName);
            for (const std::string& param : toldParams(written)) params.push_back(param);
            asDeclared(*name, [&] { resolveMethod(item, item.methods[0], false); });
        }
        if (std::exchange(mixesBuffers, savedMixes)) {
            // Its own buffer of `T`s has typed slots, the pack's has not: what is passed between them is the generic body's to do.
            errors.resize(before);
            typedCopies.pop_back();
            *request.copy = std::nullopt;
            refusedCopies.add(copyKey(request.callee, request.arguments));
            if (!is<TopLevelFunc>(copy)) table.forgetMethod(cast<TopLevelImpl>(copy).typeName, *name);
            continue;
        }
        std::string types;
        for (size_t at = 0; at < request.arguments.size(); at++) {
            types += (at > 0 ? ", " : "") + params[at] + " = " + displayName(request.arguments[at]);
        }
        for (size_t at = before; at < errors.size(); at++) errors[at] += " (in '" + substringAfterLast(request.callee, "__") + "' with " + types + ")";
    }
    redundantQualifiers = std::move(qualifiers);
    table.stability.owner = std::move(stability);
    table.semanticFacts.enabled = recording;
    return errors;
}

}  // namespace azora
