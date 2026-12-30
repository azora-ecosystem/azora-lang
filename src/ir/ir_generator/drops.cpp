// IrGenerator: drop descriptors - how generic code destroys a `T` it lets go of,
// and compares two of them no bound says are `Equal`.
//
// Erased code cannot name the type of the value it destroys. A generic pack
// that stores a type parameter itself (`T`, the slots of a `T^` or an
// `Array<T>`) therefore carries one hidden `Int` per such parameter in its IR
// layout (OwnershipCleanup::dropField), filled where the pack is built: one
// more than the type argument's witness descriptor, or 0 where the building
// code does not know it. The language never sees the field, so derived
// equality, hashing and reflection do not either. When generic code overwrites
// what such a field holds, `__witness_drop(d, value)` destroys the old value
// as the type `d` describes; 0 destroys nothing. A generic function knows its
// type parameters' descriptors the way it knows their witnesses: each is a
// hidden parameter its callers fill.
//
// An erased slot holds a value's bits, and two equal values may differ in
// them: two texts are two addresses. `a == b` on a `T` no bound says is `Equal`
// is therefore `__witness_same(d, a, b)`, the concrete type's own `==`. A type
// with nothing to destroy whose `==` is not a comparison of bits is described
// by the negative of one more than its witness descriptor: what destroys acts
// on a positive descriptor alone. 0 compares the bits.
#include "ir/ir_generator.h"

#include "frontend/ast_util.h"
#include "ir/mangling.h"
#include "ir/ownership_cleanup.h"
#include "semantic/comparison_dispatch.h"
#include "semantic/program_passes.h"

#include <algorithm>

namespace azora {

/**
 * Finds the type parameters each generic pack of [program] has a drop field
 * for, in declaration order: those it stores itself, and those of the packs it
 * holds that have one, for its own code builds and fills them.
 */
void IrGenerator::initPackDrops(const Program& program) {
    packDropParams.clear();
    // A pack may be declared before the one it holds, or hold itself: until no pack gains one.
    for (bool grown = true; grown;) {
        grown = false;
        for (const TopLevel& item : program.items) {
            const TopLevelPack* pack = as<TopLevelPack>(item);
            if (!pack || pack->isBridge || pack->isUnion || pack->typeParams.empty()) continue;
            std::vector<std::string> carried;
            for (const std::string& tp : pack->typeParams) {
                for (const PackField& f : pack->fields) {
                    // A borrow owns nothing.
                    if (borrowedRef(f.type)) continue;
                    std::optional<size_t> stored = OwnershipCleanup::storedParameter(IrTypes::resolve(arena, f.type), pack->typeParams);
                    if ((!stored || pack->typeParams[*stored] != tp) && !heldInside(f.type, tp)) continue;
                    carried.push_back(tp);
                    break;
                }
            }
            auto known = packDropParams.find(pack->name);
            if (carried.empty() || (known != packDropParams.end() && known->second == carried)) continue;
            packDropParams[pack->name] = carried;
            grown = true;
        }
    }
}

/**
 * Whether a value of type [ref] holds a pack with a drop field for type
 * parameter [param], or an array of it inside another collection: whoever adds
 * to `Array<Array<T>>` makes arrays of `T`.
 */
bool IrGenerator::heldInside(const TypeRef& ref, const std::string& param) {
    if (const TypeRefNullable* n = as<TypeRefNullable>(ref)) return heldInside(n->inner, param);
    if (const TypeRefPointer* p = as<TypeRefPointer>(ref)) return heldInside(p->inner, param);
    if (const TypeRefArray* a = as<TypeRefArray>(ref)) return heldInside(a->element, param);
    const TypeRefNamed* n = as<TypeRefNamed>(ref);
    if (!n) return false;
    auto dropped = packDropParams.find(n->name);
    auto params = packTypeParams.find(n->name);
    for (size_t i = 0; i < n->args.size(); i++) {
        if (heldInside(n->args[i], param)) return true;
        const TypeRefNamed* arg = as<TypeRefNamed>(n->args[i]);
        bool bare = arg && arg->name == param;
        if (!bare && !is<TypeRefReference>(n->args[i]) && OwnershipCleanup::storedParameter(IrTypes::resolve(arena, n->args[i]), {param})) return true;
        if (!arg || arg->name != param || dropped == packDropParams.end() || params == packTypeParams.end() || i >= params->second.size()) continue;
        if (std::find(dropped->second.begin(), dropped->second.end(), params->second[i]) != dropped->second.end()) return true;
    }
    return false;
}

/**
 * The type parameters each function of [program] lowered here takes a drop
 * descriptor for: all of a generic function's but a const one and a
 * heterogeneous pack's. An inline function or a runtime placeholder is never
 * lowered, so it takes none.
 */
void IrGenerator::initDropParams(const Program& program) {
    functionDropParams.clear();
    for (const TopLevel& item : program.items) {
        const TopLevelFunc* func = as<TopLevelFunc>(item);
        if (!func) continue;
        const FuncDecl& decl = func->decl;
        if (decl.isInline || (program.injectedNames.contains(decl.name) && Intrinsics::isRuntime(decl.name))) continue;
        std::vector<std::string> params;
        for (const std::string& tp : decl.typeParams) {
            if (!decl.constParams.contains(tp) && (!decl.variadicParam || *decl.variadicParam != tp)) params.push_back(tp);
        }
        if (!params.empty()) functionDropParams[decl.name] = params;
    }
}

/** How `__witness_drop` destroys a value of [type]. */
IrGenerator::DropKind IrGenerator::dropKind(const IrType& type) {
    const IrTypeNullable* nullable = irAs<IrTypeNullable>(type);
    IrType inner = nullable ? nullable->inner : type;
    if (IrTypes::crossesInCell(type)) return DropKind::Cell;
    if (irIs<IrTypeArray>(inner) || irIs<IrTypeString>(inner)) return DropKind::Purge;
    if (irIs<IrTypeTuple>(inner)) return table.conformsTo("Int", "Copy") ? DropKind::Purge : DropKind::None;
    if (const IrTypeFunction* function = irAs<IrTypeFunction>(inner)) return function->isForeign ? DropKind::None : DropKind::Purge;
    if (const IrTypeNamed* named = irAs<IrTypeNamed>(inner)) {
        if (table.lookupSlot(named->name) && !table.lookupFail(named->name)) return DropKind::Purge;
        if (table.lookupSpec(named->name)) return implemented(named->name) ? DropKind::Purge : DropKind::None;
        const StructType* s = table.lookupStruct(named->name);
        if (s && !s->isBridge && !s->isUnion && !table.lookupEnum(named->name) && !table.lookupFail(named->name)) return DropKind::Purge;
    }
    return DropKind::None;
}

/** Whether some pack implements [spec], whose values are then packs behind a view. */
bool IrGenerator::implemented(const std::string& spec) {
    for (const TraitConformance& c : table.allConformances()) {
        const StructType* s = !c.isDecorator && c.contractName == spec ? table.lookupStruct(c.typeName) : nullptr;
        if (s && !s->isBridge) return true;
    }
    return false;
}

/** Whether [type] declares an `==` that takes another [type]. */
bool IrGenerator::declaresEqual(const IrTypeNamed& type) {
    std::optional<ComparisonPlan> plan = comparisonPlan(TokenType::EQUAL_EQUAL, type.name, operandKeyOf(IrType(const_cast<IrTypeNamed*>(&type))), table);
    const FunctionSymbol* operation = plan ? table.lookupFunction(plan->mangled) : nullptr;
    if (!operation || operation->params.size() < 2) return false;
    const IrTypeNamed* operand = irAs<IrTypeNamed>(operation->params[1].second);
    return operand && (operand->name == type.name || table.conformsTo(type.name, operand->name));
}

/** Whether `==` compares two values of [type], each part by its own `==`. */
bool IrGenerator::comparable(const IrType& type) {
    switch (type.kind()) {
        case IrTypeKind::Any:
        case IrTypeKind::Function:
        case IrTypeKind::Map:
        case IrTypeKind::Set:
        case IrTypeKind::Task:
        case IrTypeKind::Variant:
            return false;
        case IrTypeKind::Tuple: {
            const std::vector<IrType>& elements = irCast<IrTypeTuple>(type).elements;
            return std::all_of(elements.begin(), elements.end(), [&](const IrType& e) { return comparable(e); });
        }
        case IrTypeKind::Array: return comparable(irCast<IrTypeArray>(type).element);
        case IrTypeKind::Nullable: return comparable(irCast<IrTypeNullable>(type).inner);
        case IrTypeKind::Named: {
            const IrTypeNamed& n = irCast<IrTypeNamed>(type);
            return table.lookupEnum(n.name) || table.lookupFail(n.name) || table.lookupSlot(n.name) || declaresEqual(n);
        }
        default: return true;
    }
}

/** Whether `==` on [type] asks more than whether two erased slots hold the same bits. */
bool IrGenerator::comparedByValue(const IrType& type) {
    const IrTypeNullable* nullable = irAs<IrTypeNullable>(type);
    const IrType& inner = nullable ? nullable->inner : type;
    switch (inner.kind()) {
        case IrTypeKind::String: return true;
        case IrTypeKind::Tuple:
        case IrTypeKind::Array:
            return comparable(inner);
        case IrTypeKind::Named: {
            const IrTypeNamed& n = irCast<IrTypeNamed>(inner);
            return table.lookupSlot(n.name) || declaresEqual(n);
        }
        // `0.0 == -0.0`, and a NaN equals nothing; a value held in a cell has that cell's address in its slot.
        default: return IrTypes::isFloat(inner) || IrTypes::crossesInCell(type);
    }
}

/** Whether a value of [type] is held erased, or an optional one is. */
bool IrGenerator::heldErased(const IrType& type) {
    const IrTypeNullable* n = irAs<IrTypeNullable>(type);
    return irIs<IrTypeAny>(n ? n->inner : type);
}

/**
 * Whether `==` on [type], [written] so, calls or walks something: it is no
 * number, truth value, character, text or plain case, which the backends
 * compare. A type parameter's values are compared as its descriptor says.
 */
bool IrGenerator::comparedApart(const IrType& type, const TypeRef& written) {
    if (heldErased(type)) {
        std::optional<std::string> param = describedParam(written);
        return param && dropSources.contains(*param);
    }
    if (irIs<IrTypeNullable>(type) || irIs<IrTypeTuple>(type) || irIs<IrTypeArray>(type)) return true;
    const IrTypeNamed* n = irAs<IrTypeNamed>(type);
    return n && (table.lookupSlot(n->name) || declaresEqual(*n));
}

/** Whether [type] mentions a type the code here cannot name: `Any`, or one of its own type parameters. */
bool IrGenerator::dropUnknown(const IrType& type) {
    switch (type.kind()) {
        case IrTypeKind::Any:
            return true;
        case IrTypeKind::Named: {
            const IrTypeNamed& n = irCast<IrTypeNamed>(type);
            if (n.args.empty() && (currentGenericTypeParams.contains(n.name) || scopeTypeParams.contains(n.name))) return true;
            for (const IrType& arg : n.args) {
                if (dropUnknown(arg)) return true;
            }
            return false;
        }
        case IrTypeKind::Nullable:
            return dropUnknown(irCast<IrTypeNullable>(type).inner);
        case IrTypeKind::Array:
            return dropUnknown(irCast<IrTypeArray>(type).element);
        case IrTypeKind::Pointer:
            return dropUnknown(irCast<IrTypePointer>(type).inner);
        case IrTypeKind::Tuple:
            for (const IrType& element : irCast<IrTypeTuple>(type).elements) {
                if (dropUnknown(element)) return true;
            }
            return false;
        case IrTypeKind::Function: {
            const IrTypeFunction& f = irCast<IrTypeFunction>(type);
            for (const IrType& p : f.params) {
                if (dropUnknown(p)) return true;
            }
            return dropUnknown(f.ret);
        }
        default:
            return false;
    }
}

/**
 * What a drop field holds for type argument [type]: the enclosing code's own
 * descriptor for one of its type parameters it has one for; the concrete
 * type's descriptor plus one, negative when it has nothing to destroy; or 0 -
 * unknown, or nothing to destroy and compared by its bits.
 */
IrExpr IrGenerator::dropDescriptor(const IrType& type) {
    if (const IrTypeNamed* n = irAs<IrTypeNamed>(type); n && n->args.empty()) {
        if (const IrExpr* source = dropSources.get(n->name)) return *source;
    }
    OrderedSet<std::string> needs;
    if (!dropUnknown(type)) {
        if (dropKind(type) != DropKind::None) needs.add(Witnesses::DROP);
        if (comparedByValue(type)) needs.add(Witnesses::SAME);
        if (!dispatchSpecs.empty()) {
            const auto* pack = irAs<IrTypeNamed>(type);
            std::string owner = pack ? pack->name : toString(type);
            for (const auto& spec : dispatchSpecs) {
                if (spec == Witnesses::CLONE ? table.isClonable(type) : table.conformsTo(owner, spec)) needs.add(spec);
            }
        }
    }
    if (needs.empty()) return make(arena, IrExprIntLiteral{0, IrTypes::intType()});
    if (needs.contains(Witnesses::DROP)) witnessDispatchers.add("__witness_drop");
    int32_t id = (int32_t)cast<IrExprIntLiteral>(descriptorOf(type, needs, "", 0)).value;
    return make(arena, IrExprIntLiteral{describedAs(id, type), IrTypes::intType(), std::nullopt, true});
}

/** The drop descriptor of [type], whose witness descriptor is [id]. */
int64_t IrGenerator::describedAs(int32_t id, const IrType& type) { return dropKind(type) == DropKind::None ? -((int64_t)id + 1) : (int64_t)id + 1; }

/**
 * What a drop field or a drop parameter gets for the type argument written as
 * [written]: the enclosing code's own descriptor for one of its type
 * parameters, else the concrete type's; 0 where neither is known.
 */
IrExpr IrGenerator::dropOf(const TypeRef& written) {
    // A borrowed type argument describes a view. Its owner retains the destructor.
    if (IrTypes::borrowOf(written)) return make(arena, IrExprIntLiteral{OwnershipCleanup::BORROWED_SLOT, IrTypes::intType()});
    TypeRef ref = written ? stripRef(written) : TypeRef{};
    if (!ref || isHole(ref)) return make(arena, IrExprIntLiteral{0, IrTypes::intType()});
    const TypeRefNamed* n = as<TypeRefNamed>(ref);
    if (n && n->args.empty() && (scopeTypeParams.contains(n->name) || currentGenericTypeParams.contains(n->name))) {
        const IrExpr* source = dropSources.get(n->name);
        return source ? *source : make(arena, IrExprIntLiteral{0, IrTypes::intType()});
    }
    return dropDescriptor(resolveType(ref, currentGenericTypeParams));
}

/**
 * How an array built here keeps its elements, declared as [element], where
 * that is a type parameter: it is the type argument's to say, asked of its
 * drop descriptor (`__witness_elements`). None for anything else, or where
 * nobody describes the parameter.
 */
IrExpr IrGenerator::describedElements(const TypeRef& element) {
    const TypeRefNamed* param = as<TypeRefNamed>(element);
    const IrExpr* source = param && param->args.empty() ? dropSources.get(param->name) : nullptr;
    if (!source) return IrExpr{};
    if (const IrExprIntLiteral* known = as<IrExprIntLiteral>(*source); known && known->value <= 0) return IrExpr{};
    witnessDispatchers.add("__witness_elements");
    return call("__witness_elements", {*source}, IrTypes::intType());
}

/** What each type parameter [pack] has a drop field for is described with, given the type arguments [args]. */
OrderedMap<std::string, IrExpr> IrGenerator::packDrops(const std::string& pack, const std::vector<TypeRef>& args) {
    OrderedMap<std::string, IrExpr> drops;
    auto dropped = packDropParams.find(pack);
    if (dropped == packDropParams.end()) return drops;
    const std::vector<std::string>& params = packTypeParams[pack];
    for (const std::string& param : dropped->second) {
        size_t at = (size_t)(std::find(params.begin(), params.end(), param) - params.begin());
        drops.set(param, dropOf(at < args.size() ? args[at] : TypeRef{}));
    }
    return drops;
}

/** As above for [value], declared as a [pack]; nothing for one no declaration tells the type of. */
OrderedMap<std::string, IrExpr> IrGenerator::declaredDrops(const Expr& value, const std::string& pack) {
    const TypeRefNamed* declared = as<TypeRefNamed>(stripRef(declaredRefOf(value)));
    return declared && declared->name == pack ? packDrops(pack, declared->args) : OrderedMap<std::string, IrExpr>{};
}

/**
 * The type arguments of a construction of [pack]: those it wrote, else those
 * of the type it is expected to build, else those it was inferred to have.
 * `.()` writes what its position expects, where a type parameter of the code
 * around it is only `Any`: the declared type names it.
 */
std::vector<TypeRef> IrGenerator::constructionArgs(const std::string& pack, const std::vector<TypeRef>& written,
                                                   const std::optional<std::vector<TypeRef>>& inferred) {
    auto erased = [](const TypeRef& ref) {
        const TypeRefNamed* n = as<TypeRefNamed>(ref);
        return n && n->name == "Any";
    };
    const TypeRefNamed* expected = as<TypeRefNamed>(stripRef(builtRef));
    if (expected && expected->name != pack) expected = nullptr;
    std::vector<TypeRef> args = written;
    if (args.empty() && expected) args = expected->args;
    for (size_t i = 0; expected && i < args.size() && i < expected->args.size(); i++) {
        if (erased(args[i]) || IrTypes::borrowOf(expected->args[i])) args[i] = expected->args[i];
    }
    if (args.empty() && inferred) args = *inferred;
    return args;
}

/**
 * [declared], a type in the code of [pack], where the pack is built with the
 * type arguments [args]: `ArrayList<T>` of a `Bag<Box>` is an
 * `ArrayList<Box>`. None when they do not tell every parameter.
 */
TypeRef IrGenerator::builtWith(const std::string& pack, const std::vector<TypeRef>& args, const TypeRef& declared) {
    auto params = packTypeParams.find(pack);
    if (!declared || params == packTypeParams.end() || params->second.empty()) return declared;
    if (args.size() != params->second.size()) return TypeRef{};
    OrderedMap<std::string, TypeRef> by;
    for (size_t i = 0; i < args.size(); i++) {
        if (!args[i]) return TypeRef{};
        by.set(params->second[i], args[i]);
    }
    return substituteTypeParams(declared, by);
}

/** A construction given its drop fields: [names] and [values] gain one each, as [drops] describes them. */
void IrGenerator::appendDrops(const OrderedMap<std::string, IrExpr>& drops, std::vector<std::string>& names, std::vector<IrExpr>& values) {
    for (const auto& [param, descriptor] : drops) {
        names.push_back(OwnershipCleanup::dropField(param));
        values.push_back(descriptor);
    }
}

/**
 * The type arguments a construction of [pack] gives it, read off the declared
 * types of the arguments [supplied] for its fields [fieldNames] (in field
 * order): what generic code builds from its own values the resolver leaves
 * uninferred. One no argument names is empty; none at all when nothing does.
 */
std::optional<std::vector<TypeRef>> IrGenerator::builtTypeArgs(const std::string& pack, const std::vector<std::string>& fieldNames,
                                                              const std::vector<Expr>& supplied) {
    auto pp = packTypeParams.find(pack);
    auto fields = packFieldRefs.find(pack);
    if (pp == packTypeParams.end() || fields == packFieldRefs.end()) return std::nullopt;
    std::vector<TypeRef> args;
    bool any = false;
    for (const std::string& param : pp->second) {
        TypeRef found;
        for (size_t i = 0; i < fieldNames.size() && i < supplied.size() && !found; i++) {
            const TypeRef* declared = fields->second.get(fieldNames[i]);
            const Expr& value = is<ExprNamedArg>(supplied[i]) ? cast<ExprNamedArg>(supplied[i]).value : supplied[i];
            if (!declared || !value) continue;
            if (TypeRef actual = declaredRefOf(value)) found = bindingIn(*declared, actual, param);
        }
        any = any || (bool)found;
        args.push_back(found);
    }
    if (!any) return std::nullopt;
    return args;
}

/**
 * The drop descriptors a call to generic [callee] passes after its witnesses,
 * one per type parameter it takes one for, read off the type arguments the
 * call gives it ([typeParams] names them), else off the type its result is
 * expected to be; 0 for one the caller cannot name.
 */
std::vector<IrExpr> IrGenerator::dropArgs(const std::string& callee, const ExprCall& callExpr, const std::vector<std::string>& typeParams,
                                          const std::vector<IrExpr>& arguments) {
    auto dropped = functionDropParams.find(callee);
    if (dropped == functionDropParams.end()) return {};
    const FuncDecl* decl = nullptr;
    if (auto it = functionDecls.find(callee); it != functionDecls.end()) decl = it->second;
    std::vector<IrExpr> out;
    for (const std::string& param : dropped->second) {
        if (TypeRef ref = calledTypeArg(decl, callExpr, typeParams, param)) {
            out.push_back(dropOf(ref));
        } else if (IrType type = fixedArgumentType(decl, param, arguments)) {
            out.push_back(dropDescriptor(type));
        } else {
            const TypeRefNamed* returned = decl ? as<TypeRefNamed>(decl->returnType.ref) : nullptr;
            const TypeRefNamed* expected = as<TypeRefNamed>(builtRef);
            bool told = returned && expected && returned->name == expected->name;
            out.push_back(dropOf(told ? bindingIn(decl->returnType.ref, builtRef, param) : TypeRef{}));
        }
    }
    return out;
}

/**
 * What a `.()` written as argument [index] of a [call] to generic [func] is
 * expected to be: the parameter's type in the type arguments the call gives
 * it. None for any other argument, or when the call does not tell them all.
 */
TypeRef IrGenerator::expectedArgument(const FunctionSymbol& func, const ExprCall& call, size_t index) {
    auto found = functionDecls.find(func.name);
    if (found == functionDecls.end() || !is<ExprInferredMember>(call.args[index])) return TypeRef{};
    const FuncDecl& decl = *found->second;
    if (decl.typeParams.empty() || index >= decl.params.size() || decl.params[index].variadic) return TypeRef{};
    OrderedMap<std::string, TypeRef> by;
    for (const std::string& param : decl.typeParams) {
        TypeRef given = calledTypeArg(&decl, call, decl.typeParams, param);
        if (!given) return TypeRef{};
        by.set(param, given);
    }
    return substituteTypeParams(decl.params[index].type, by);
}

/** The drop descriptors a literal built for [target] passes to its generic factory [factory]. */
std::vector<IrExpr> IrGenerator::factoryDropArgs(const std::string& factory, const IrTypeNamed& target) {
    auto dropped = functionDropParams.find(factory);
    if (dropped == functionDropParams.end()) return {};
    std::vector<std::string> params;
    if (auto it = functionDecls.find(factory); it != functionDecls.end()) params = it->second->typeParams;
    std::vector<TypeRef> expected;
    if (const TypeRefNamed* n = as<TypeRefNamed>(stripRef(builtRef))) expected = n->args;
    std::vector<IrExpr> out;
    for (const std::string& param : dropped->second) {
        size_t at = (size_t)(std::find(params.begin(), params.end(), param) - params.begin());
        IrType concrete = at < target.args.size() ? target.args[at] : IrType{};
        if (concrete && !irIs<IrTypeAny>(concrete)) out.push_back(dropDescriptor(concrete));
        else out.push_back(dropOf(at < expected.size() ? expected[at] : TypeRef{}));
    }
    return out;
}

/**
 * Where the code of [func], generic over [typeParams], reads their drop
 * descriptors: [sources] (a member's receiver), else a parameter holding a pack
 * that stores one.
 */
OrderedMap<std::string, IrExpr> IrGenerator::dropSourcesOf(const FuncDecl& func, const std::vector<std::string>& typeParams,
                                                           OrderedMap<std::string, IrExpr> sources) {
    std::vector<const Param*> carriers;
    if (func.extensionReceiver) carriers.push_back(&*func.extensionReceiver);
    for (const Param& p : func.params) carriers.push_back(&p);
    for (const Param* param : carriers) {
        const TypeRefNamed* namedRef = as<TypeRefNamed>(stripRef(param->type));
        if (!namedRef) continue;
        auto dropped = packDropParams.find(namedRef->name);
        if (dropped == packDropParams.end()) continue;
        std::vector<std::string> packParams;
        if (auto pp = packTypeParams.find(namedRef->name); pp != packTypeParams.end()) packParams = pp->second;
        for (const std::string& packParam : dropped->second) {
            size_t at = (size_t)(std::find(packParams.begin(), packParams.end(), packParam) - packParams.begin());
            if (at >= namedRef->args.size()) continue;
            const TypeRefNamed* arg = as<TypeRefNamed>(namedRef->args[at]);
            if (!arg || !arg->args.empty() || sources.contains(arg->name)) continue;
            if (std::find(typeParams.begin(), typeParams.end(), arg->name) == typeParams.end()) continue;
            IrExpr holder = var(resolveName(param->name), named(namedRef->name));
            sources.set(arg->name, make(arena, IrExprMember{holder, OwnershipCleanup::dropField(packParam), IrTypes::intType()}));
        }
    }
    return sources;
}

/** The drop descriptors a member of [typeName] reads off its receiver [receiver]. */
OrderedMap<std::string, IrExpr> IrGenerator::receiverDropSources(const std::string& typeName, const IrExpr& receiver) {
    OrderedMap<std::string, IrExpr> sources;
    auto dropped = packDropParams.find(typeName);
    if (dropped == packDropParams.end()) return sources;
    for (const std::string& param : dropped->second) {
        sources.set(param, make(arena, IrExprMember{receiver, OwnershipCleanup::dropField(param), IrTypes::intType()}));
    }
    return sources;
}

/**
 * What member call [call] returns: its declared result in its receiver's type
 * arguments, and in those its own type parameters take - written, else read
 * off what its arguments were declared as.
 */
TypeRef IrGenerator::memberCallRefOf(const ExprMethodCall& call) {
    TypeRef returned = memberRefOf(call.target, call.name);
    const TypeRefNamed* owner = as<TypeRefNamed>(stripRef(declaredRefOf(call.target)));
    if (!returned || !owner) return returned;
    std::optional<std::string> mangled = table.lookupMethod(owner->name, call.name);
    const FunctionSymbol* f = mangled ? table.lookupFunction(*mangled) : nullptr;
    if (!f) return returned;
    std::vector<std::string> packParams;
    if (auto pp = packTypeParams.find(owner->name); pp != packTypeParams.end()) packParams = pp->second;
    std::vector<std::string> own;
    for (const std::string& tp : f->typeParams) {
        if (std::find(packParams.begin(), packParams.end(), tp) == packParams.end()) own.push_back(tp);
    }
    // The receiver, when the symbol lists it, comes before the written arguments.
    size_t offset = f->paramTypeRefs.size() >= call.args.size() ? f->paramTypeRefs.size() - call.args.size() : 0;
    OrderedMap<std::string, TypeRef> by;
    for (size_t k = 0; k < own.size(); k++) {
        TypeRef found = k < call.typeArgs.size() && !isHole(call.typeArgs[k]) ? call.typeArgs[k] : TypeRef{};
        for (size_t i = 0; i < call.args.size() && offset + i < f->paramTypeRefs.size() && !found; i++) {
            const Expr& arg = is<ExprNamedArg>(call.args[i]) ? cast<ExprNamedArg>(call.args[i]).value : call.args[i];
            if (TypeRef declared = declaredRefOf(arg)) found = bindingIn(f->paramTypeRefs[offset + i], declared, own[k]);
        }
        if (found) by.set(own[k], found);
    }
    return by.empty() ? returned : substituteTypeParams(returned, by);
}

/**
 * A binding [binding] of [type], declared with or assigned the pack a member
 * call ([initializer]) handed back: a member generic over its own type
 * parameters takes no descriptors for them, so the pack may have been built
 * not knowing its type arguments - but this call names them, and its drop
 * fields are written right after it. A function takes its descriptors from its
 * caller, so what it returns needs none. One the call returns borrowed is
 * left alone.
 */
void IrGenerator::stampDrops(const std::string& binding, const IrType& type, const Expr& initializer) {
    Expr value = initializer;
    while (const ExprGrouping* g = as<ExprGrouping>(value)) value = g->expr;
    const ExprMethodCall* m = as<ExprMethodCall>(value);
    if (!m) return;
    TypeRef ref = memberCallRefOf(*m);
    const TypeRefNamed* built = as<TypeRefNamed>(ref);
    const IrTypeNamed* holder = irAs<IrTypeNamed>(type);
    if (!built || !holder || holder->name != built->name) return;
    auto dropped = packDropParams.find(built->name);
    if (dropped == packDropParams.end()) return;
    std::vector<std::string> params;
    if (auto pp = packTypeParams.find(built->name); pp != packTypeParams.end()) params = pp->second;
    if (built->args.size() != params.size()) return;
    for (const std::string& param : dropped->second) {
        size_t at = (size_t)(std::find(params.begin(), params.end(), param) - params.begin());
        IrExpr descriptor = dropOf(built->args[at]);
        const IrExprIntLiteral* known = as<IrExprIntLiteral>(descriptor);
        if (known && known->value == 0) continue;
        pendingAfter.push_back(make(arena, IrStmtMemberAssign{var(binding, type), OwnershipCleanup::dropField(param), descriptor}));
    }
}

/** The type parameter of [typeName] a member's by-value result of type [ref] is a value of (`T` or `T?`), when the pack stores it. */
std::optional<std::string> IrGenerator::droppedResult(const std::string& typeName, const TypeRef& ref) {
    auto dropped = packDropParams.find(typeName);
    if (dropped == packDropParams.end() || !ref || is<TypeRefReference>(ref)) return std::nullopt;
    TypeRef held = ref;
    if (const TypeRefNullable* n = as<TypeRefNullable>(held)) held = n->inner;
    const TypeRefNamed* named = as<TypeRefNamed>(held);
    if (!named || !named->args.empty()) return std::nullopt;
    for (const std::string& param : dropped->second) {
        if (param == named->name) return param;
    }
    return std::nullopt;
}

/** For each of a member's parameters ([symbol]'s), the type parameter of [typeName] it holds a value of by value, or "". */
std::vector<std::string> IrGenerator::droppedArguments(const std::string& typeName, const FuncDecl& method, const FunctionSymbol& symbol) {
    std::vector<std::string> held(symbol.params.size());
    if (!packDropParams.count(typeName)) return held;
    for (size_t i = 0; i < symbol.params.size(); i++) {
        for (const Param& p : method.params) {
            if (p.name != symbol.params[i].first || p.modifier != ParamModifier::NONE) continue;
            if (std::optional<std::string> param = droppedResult(typeName, p.type); param && !is<TypeRefNullable>(p.type)) held[i] = *param;
        }
    }
    bool any = false;
    for (const std::string& h : held) any = any || !h.empty();
    return any ? held : std::vector<std::string>{};
}

/**
 * For each of generic function [func]'s parameters ([symbol]'s), the type
 * parameter it holds a value of by value when [drops] reads that one's
 * descriptor off a hidden parameter, or "".
 */
std::vector<std::string> IrGenerator::heldTypeParams(const FuncDecl& func, const FunctionSymbol& symbol, const OrderedMap<std::string, IrExpr>& drops) {
    std::vector<std::string> held(symbol.params.size());
    bool any = false;
    for (size_t i = 0; i < symbol.params.size(); i++) {
        for (const Param& p : func.params) {
            if (p.name != symbol.params[i].first || p.modifier != ParamModifier::NONE || p.variadic) continue;
            const TypeRefNamed* n = as<TypeRefNamed>(p.type);
            const IrExpr* source = n && n->args.empty() ? drops.get(n->name) : nullptr;
            if (source && is<IrExprVar>(*source)) {
                held[i] = n->name;
                any = true;
            }
        }
    }
    return any ? held : std::vector<std::string>{};
}

/** The type parameter in scope [operand] is declared to hold a value of (`T` or `T?`), or none. */
std::optional<std::string> IrGenerator::describedParam(const Expr& operand) { return describedParam(declaredRefOf(operand)); }

/** The type parameter in scope [written] names (`T` or `T?`), or none. */
std::optional<std::string> IrGenerator::describedParam(const TypeRef& written) {
    TypeRef ref = stripRef(written);
    if (const TypeRefNullable* n = as<TypeRefNullable>(ref)) ref = stripRef(n->inner);
    const TypeRefNamed* n = as<TypeRefNamed>(ref);
    if (!n || !n->args.empty() || !scopeTypeParams.contains(n->name)) return std::nullopt;
    return n->name;
}

/**
 * `a == b` ([left], [right], lowered to [l] and [r]) where either is a value of a
 * type parameter, or an optional one: compared as the concrete type the code's
 * drop descriptor for it names. None when neither is declared as one, they are
 * not of the same one, or no descriptor says which type it is.
 */
IrExpr IrGenerator::describedEqual(const Expr& left, const Expr& right, const IrExpr& l, const IrExpr& r) {
    auto isNull = [](const IrExpr& value) {
        const IrExprVar* v = as<IrExprVar>(value);
        return v && v->name == "__null";
    };
    if (!heldErased(typeOf(l)) || !heldErased(typeOf(r)) || isNull(l) || isNull(r)) return IrExpr{};
    std::optional<std::string> param = describedParam(left);
    std::optional<std::string> other = describedParam(right);
    // An erased value no declaration tells the type of can only be of the one type parameter there is.
    auto untold = [&](const Expr& operand) { return !declaredRefOf(operand) && scopeTypeParams.size() == 1; };
    if (!param && untold(left)) param = other;
    if (!other && untold(right)) other = param;
    if (!param || param != other) return IrExpr{};
    const IrExpr* source = dropSources.get(*param);
    if (!source) return IrExpr{};
    if (irIs<IrTypeAny>(typeOf(l)) && irIs<IrTypeAny>(typeOf(r))) return witnessCall("__witness_same", {*source, l, r}, IrTypes::boolean());
    IrType optional = make(arena, IrTypeNullable{IrTypes::any()});
    return witnessCall("__witness_same_optional", {*source, intoNullable(l, optional), intoNullable(r, optional)}, IrTypes::boolean());
}

/**
 * `__witness_same(d, a, b)`: whether [a] equals [b], two values of the type drop
 * descriptor [d] describes, by that type's own `==`; by their bits for a type no
 * branch names. `__witness_same_optional` is the same for two `T?` ([optional]).
 * An absent value equals only another absent one.
 */
IrTopLevel IrGenerator::sameDispatch(bool optional) {
    table.pushScope();
    pushNameScope();
    struct Restore {
        IrGenerator& self;
        ~Restore() {
            self.popNameScope();
            self.table.popScope();
        }
    } restore{*this};
    IrType slotType = optional ? IrType(make(arena, IrTypeNullable{IrTypes::any()})) : IrTypes::any();
    IrExpr descriptor = var("__descriptor", IrTypes::intType());
    std::vector<IrExpr> slots{var("__slot0", slotType), var("__slot1", slotType)};
    auto equal = [&](const IrExpr& a, const IrExpr& b) -> IrExpr { return make(arena, IrExprBinary{a, IrBinaryOp::EQ, b, IrTypes::boolean()}); };
    auto answer = [&](const IrExpr& value) -> IrStmt { return make(arena, IrStmtReturn{value}); };
    std::vector<IrStmt> body;
    for (size_t id = 0; id < witnessTypes.size(); id++) {
        auto needs = witnessNeeds.find((int32_t)id);
        if (needs == witnessNeeds.end() || !needs->second.contains(Witnesses::SAME)) continue;
        IrType type = witnessTypes.entries[id].second;
        const IrTypeNullable* nullable = irAs<IrTypeNullable>(type);
        IrType held = nullable ? nullable->inner : type;
        std::vector<IrStmt> branch;
        std::vector<IrExpr> values = slots;
        if (optional || nullable) {
            // A `T?` holds the cell a `T` that is an optional crosses in, so it is read as an optional of one.
            bool cell = optional && IrTypes::optionalInCell(type);
            IrType wrapped = nullable && !cell ? type : IrType(make(arena, IrTypeNullable{type}));
            for (size_t i = 0; i < slots.size(); i++) {
                std::string name = registerName("__optional" + std::to_string(id) + "_" + std::to_string(i));
                branch.push_back(make(arena, IrStmtFinDecl{name, wrapped, optional ? intoNullable(slots[i], wrapped) : slots[i]}));
                values[i] = var(name, wrapped);
            }
            answerAbsent(branch, values[0], values[1]);
            for (IrExpr& value : values) value = make(arena, IrExprNumCast{value, held});
        }
        IrExpr same = equalAs(branch, held, values[0], values[1], "__typed" + std::to_string(id) + "_");
        branch.push_back(answer(same));
        IrExpr described = make(arena, IrExprIntLiteral{describedAs((int32_t)id, type), IrTypes::intType(), std::nullopt, true});
        body.push_back(make(arena, IrStmtIf{equal(descriptor, described), std::move(branch), std::nullopt}));
    }
    body.push_back(answer(equal(slots[0], slots[1])));
    IrFunction function{optional ? "__witness_same_optional" : "__witness_same",
                        {{"__descriptor", IrTypes::intType()}, {"__slot0", slotType}, {"__slot1", slotType}},
                        IrTypes::boolean(),
                        std::move(body)};
    return make(arena, IrTopLevelFunc{std::move(function)});
}

/**
 * `__witness_drop(d, value)`: destroys [value], a `T` or a `T?`, as the type
 * drop descriptor [d] describes - frees it as the allocation it is, or the
 * heap cell a 16-byte value crosses in. 0, a type with nothing to destroy,
 * or null destroys nothing.
 */
IrTopLevel IrGenerator::dropDispatch() {
    IrExpr descriptor = var("__descriptor", IrTypes::intType());
    // A `T?` comes as it is: an absent one holds null, which destroys nothing.
    IrType optional = make(arena, IrTypeNullable{IrTypes::any()});
    IrExpr slot = var("__slot0", optional);
    std::vector<IrStmt> body;
    for (size_t id = 0; id < witnessTypes.size(); id++) {
        auto needs = witnessNeeds.find((int32_t)id);
        if (needs == witnessNeeds.end() || !needs->second.contains(Witnesses::DROP)) continue;
        const IrType& type = witnessTypes.entries[id].second;
        std::vector<IrStmt> branch;
        DropKind kind = dropKind(type);
        if (kind == DropKind::None) continue;
        if (kind == DropKind::Cell) {
            branch.push_back(make(arena, IrStmtExprStmt{call("__dropCell", {slot}, type)}));
        } else {
            std::string typed = "__typed" + std::to_string(id);
            branch.push_back(make(arena, IrStmtFinDecl{typed, type, slot}));
            branch.push_back(make(arena, IrStmtExprStmt{call("__purge", {var(typed, type)}, IrTypes::unit())}));
        }
        IrExpr described = make(arena, IrExprIntLiteral{(int64_t)id + 1, IrTypes::intType(), std::nullopt, true});
        IrExpr same = make(arena, IrExprBinary{descriptor, IrBinaryOp::EQ, described, IrTypes::boolean()});
        body.push_back(make(arena, IrStmtIf{same, std::move(branch), std::nullopt}));
    }
    IrFunction function{"__witness_drop", {{"__descriptor", IrTypes::intType()}, {"__slot0", optional}}, IrTypes::unit(), std::move(body)};
    return make(arena, IrTopLevelFunc{std::move(function)});
}

/**
 * `__witness_elements(d)`: how an array keeps values of the type drop
 * descriptor [d] describes. The bytes each takes where they stand side by side
 * in it, -1 where a slot holds the allocation a value is, which goes with the
 * array, and 0 where a slot holds the value itself or [d] tells nothing.
 */
IrTopLevel IrGenerator::elementsDispatch() {
    IrExpr descriptor = var("__descriptor", IrTypes::intType());
    std::vector<IrStmt> body;
    for (size_t id = 0; id < witnessTypes.size(); id++) {
        auto needs = witnessNeeds.find((int32_t)id);
        if (needs == witnessNeeds.end() || !needs->second.contains(Witnesses::DROP)) continue;
        const IrType& type = witnessTypes.entries[id].second;
        if (dropKind(type) == DropKind::None) continue;
        IrExpr described = make(arena, IrExprIntLiteral{(int64_t)id + 1, IrTypes::intType(), std::nullopt, true});
        IrExpr same = make(arena, IrExprBinary{descriptor, IrBinaryOp::EQ, described, IrTypes::boolean()});
        IrExpr kept = call("__elementBytes", {var("__null", type)}, IrTypes::intType());
        body.push_back(make(arena, IrStmtIf{same, {make(arena, IrStmtReturn{kept})}, std::nullopt}));
    }
    body.push_back(make(arena, IrStmtReturn{make(arena, IrExprIntLiteral{0, IrTypes::intType()})}));
    IrFunction function{"__witness_elements", {{"__descriptor", IrTypes::intType()}}, IrTypes::intType(), std::move(body)};
    return make(arena, IrTopLevelFunc{std::move(function)});
}

}  // namespace azora
