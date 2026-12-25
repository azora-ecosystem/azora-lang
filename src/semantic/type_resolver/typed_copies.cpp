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

}  // namespace

/** The body being checked applies an operator to a value whose type is a type parameter's. */
void TypeResolver::noteComputed() {
    if (!checkedFunction.empty() && !currentFuncTypeParams.empty()) computingFunctions.add(checkedFunction);
}

/** Remembers a call of generic [callee], bound to [arguments]: either it knows the types, or its caller's own caller does. */
void TypeResolver::rememberGenericCall(ExprCall& call, const FuncDecl& callee, const std::vector<TypeRef>& arguments) {
    if (callee.isInline || callee.body.empty() || !callee.constParams.empty()) return;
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
    if (std::all_of(arguments.begin(), arguments.end(), [&](const TypeRef& ref) { return saysAType(ref, params); })) {
        genericCalls.push_back(GenericCall{&call, callee.name, arguments});
    } else if (!checkedFunction.empty()) {
        genericCallers.getOrPut(callee.name, {}).add(checkedFunction);
    }
}

/**
 * Gives each remembered call of a function that computes with its type parameters - or passes them to one that does - a copy of
 * the function for its types, and checks the copy, whose own calls ask for copies in turn. Run once the program has no errors;
 * answers what is wrong with a copy, as `a < b` is at a type without an order.
 */
std::vector<std::string> TypeResolver::makeTypedCopies() {
    errors.clear();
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
    OrderedSet<std::string> made;
    for (size_t i = 0; i < genericCalls.size(); i++) {
        GenericCall request = genericCalls[i];
        if (!computingFunctions.contains(request.callee)) continue;
        if (std::any_of(request.arguments.begin(), request.arguments.end(), [](const TypeRef& ref) { return depthOf(ref) > DEEPEST_TYPE; })) continue;
        const FuncDecl* written = declaredFunction(request.callee);
        const FunctionSymbol* symbol = written ? table.lookupFunction(written->name) : nullptr;
        if (!symbol) continue;
        std::string name = MonoNames::mangle(request.callee, request.arguments);
        request.call->typedCopy = name;
        if (!made.add(name)) continue;
        size_t before = errors.size();
        TypedCopy copy = typedCopy(arena, *written, *symbol, name, request.arguments, program->typeFunctions);
        table.defineFunction(std::move(copy.symbol));
        typedCopies.push_back(make(arena, TopLevelFunc{std::move(copy.decl)}));
        asDeclared(name, [&] { resolveFunction(cast<TopLevelFunc>(typedCopies.back()).decl); });
        std::string types;
        for (size_t at = 0; at < request.arguments.size(); at++) {
            types += (at > 0 ? ", " : "") + written->typeParams[at] + " = " + displayName(request.arguments[at]);
        }
        for (size_t at = before; at < errors.size(); at++) errors[at] += " (in '" + substringAfterLast(request.callee, "__") + "' with " + types + ")";
    }
    redundantQualifiers = std::move(qualifiers);
    table.stability.owner = std::move(stability);
    table.semanticFacts.enabled = recording;
    return errors;
}

}  // namespace azora
    struct Settling {
        SymbolTable& table;
        ~Settling() { table.settleDefaults(); }
    } settling{table};
