// Member types read at a receiver's type arguments (see member_types.h).
#include "semantic/member_types.h"

#include "base/collections.h"
#include "ir/mangling.h"
#include "semantic/constraints.h"

namespace azora {

namespace {

TypeRef namedRef(Arena& arena, std::string name, std::vector<TypeRef> args = {}, bool synthesized = false) {
    TypeRefNamed n;
    n.name = std::move(name);
    n.args = std::move(args);
    n.synthesized = synthesized;
    return make(arena, std::move(n));
}

TypeRef constRef(Arena& arena, int64_t value) { return make(arena, TypeRefConst{value, std::nullopt}); }

}  // namespace

IrType instantiateField(Arena& arena, const StructType& owner, const IrTypeNamed& receiver, const StructField& field) {
    if (!field.typeRef) {
        if (field.typeParamIndex >= 0 && (size_t)field.typeParamIndex < receiver.args.size()) return receiver.args[(size_t)field.typeParamIndex];
        return field.type;
    }
    OrderedMap<std::string, TypeRef> bindings;
    for (size_t index = 0; index < owner.typeParams.size(); index++) {
        if (index < receiver.args.size()) bindings.set(owner.typeParams[index], typeRefOf(arena, receiver.args[index]));
    }
    TypeRef substituted = substituteMemberType(arena, field.typeRef, bindings);
    if (sameTypeRef(substituted, field.typeRef)) return field.type;
    OrderedSet<std::string> unbound;
    for (const std::string& p : owner.typeParams) {
        if (!bindings.contains(p)) unbound.add(p);
    }
    return IrTypes::resolve(arena, substituted, unbound);
}

FunctionSymbol instantiateMember(Arena& arena, const SymbolTable& table, const IrTypeNamed& receiver, const FunctionSymbol& function) {
    // A spec owns members too: the constructor its `[…]` literals call.
    const std::vector<std::string>* ownerParams = nullptr;
    if (const StructType* s = table.lookupStruct(receiver.name)) ownerParams = &s->typeParams;
    else if (const SpecSymbol* spec = table.lookupSpec(receiver.name)) ownerParams = &spec->typeParams;
    if (!ownerParams) return function;
    if (receiver.args.empty() || ownerParams->empty()) return function;
    OrderedMap<std::string, TypeRef> bindings;
    for (size_t index = 0; index < ownerParams->size(); index++) {
        const std::string& name = (*ownerParams)[index];
        if (contains(function.typeParams, name)) continue;
        if (index >= receiver.args.size()) continue;
        if (index < receiver.constArgs.size() && receiver.constArgs[index]) {
            bindings.set(name, constRef(arena, *receiver.constArgs[index]));
        } else {
            bindings.set(name, typeRefOf(arena, receiver.args[index]));
        }
    }
    OrderedSet<std::string> unbound;
    for (const std::string& p : *ownerParams) {
        if (!bindings.contains(p)) unbound.add(p);
    }
    for (const std::string& p : function.typeParams) unbound.add(p);
    auto resolve = [&](const TypeRef& ref, const IrType& registered) -> IrType {
        TypeRef substituted = substituteMemberType(arena, ref, bindings);
        // Keep resolved aliases/type functions where no owner parameter is used.
        if (sameTypeRef(substituted, ref)) return registered;
        return IrTypes::resolve(arena, substituted, unbound);
    };
    FunctionSymbol out = function;
    out.params.clear();
    for (size_t i = 0; i < function.params.size(); i++) {
        const auto& [name, type] = function.params[i];
        out.params.emplace_back(name, i < function.paramTypeRefs.size() && function.paramTypeRefs[i] ? resolve(function.paramTypeRefs[i], type) : type);
    }
    out.returnType = function.returnTypeRef ? resolve(function.returnTypeRef, function.returnType) : function.returnType;
    return out;
}

SpecMethodSig instantiateSpecMember(Arena& arena, const SymbolTable& table, const IrTypeNamed& receiver, const SpecMethodSig& sig) {
    std::unordered_set<std::string> seen;
    const IrTypeNamed* owner = asAncestorSpec(arena, table, receiver, sig.owner, seen);
    if (!owner) return sig;
    FunctionSymbol function;
    function.name = sig.owner;
    for (size_t i = 0; i < sig.paramTypes.size(); i++) function.params.emplace_back("p" + std::to_string(i), sig.paramTypes[i]);
    function.returnType = sig.returnType;
    function.paramTypeRefs = sig.paramTypeRefs;
    function.returnTypeRef = sig.returnTypeRef;
    FunctionSymbol typed = instantiateMember(arena, table, *owner, function);
    SpecMethodSig out = sig;
    out.paramTypes.clear();
    for (const auto& p : typed.params) out.paramTypes.push_back(p.second);
    out.returnType = typed.returnType;
    return out;
}

const IrTypeNamed* asAncestorSpec(Arena& arena, const SymbolTable& table, const IrTypeNamed& receiver, const std::string& owner,
                                  std::unordered_set<std::string>& seen) {
    if (receiver.name == owner) return &receiver;
    if (!seen.insert(receiver.name).second) return nullptr;
    const SpecSymbol* spec = table.lookupSpec(receiver.name);
    if (!spec || receiver.args.size() != spec->typeParams.size()) return nullptr;
    OrderedMap<std::string, TypeRef> bindings;
    for (size_t i = 0; i < spec->typeParams.size(); i++) bindings.set(spec->typeParams[i], typeRefOf(arena, receiver.args[i]));
    for (const TypeRef& parent : spec->parents) {
        TypeRef passed = substituteMemberType(arena, parent, bindings);
        if (!is<TypeRefNamed>(passed)) continue;
        IrType seenAs = IrTypes::resolve(arena, passed);
        const IrTypeNamed* named = irAs<IrTypeNamed>(seenAs);
        if (!named) continue;
        if (const IrTypeNamed* found = asAncestorSpec(arena, table, *named, owner, seen)) return found;
    }
    return nullptr;
}

IrType indexedElementType(Arena& arena, const SymbolTable& table, const IrType& type) {
    const IrTypeNamed* named = irAs<IrTypeNamed>(type);
    if (!named) return IrType{};
    const std::string indexed = Intrinsics::INDEXED;
    if (table.lookupSpec(named->name)) {
        if (!contains(table.specAndAncestors(named->name), indexed)) return IrType{};
        const SpecMethodSig* get = table.lookupSpecMethod(named->name, "get");
        if (!get) return IrType{};
        return instantiateSpecMember(arena, table, *named, *get).returnType;
    }
    bool walkable = false;
    for (const TraitConformance& c : table.allConformances()) {
        if (c.typeName == named->name && contains(table.specAndAncestors(c.contractName), indexed)) {
            walkable = true;
            break;
        }
    }
    if (!walkable) return IrType{};
    std::optional<std::string> member = table.lookupMethod(named->name, "get");
    const FunctionSymbol* get = member ? table.lookupFunction(*member) : nullptr;
    if (!get) return IrType{};
    return instantiateMember(arena, table, *named, *get).returnType;
}

const IrTypeNamed* conformedSpec(Arena& arena, const IrTypeNamed& actual, const TraitConformance& conformance) {
    const std::vector<std::string>& params = conformance.implTypeParams;
    if (params.empty() || params.size() != actual.args.size()) return nullptr;
    OrderedMap<std::string, TypeRef> bindings;
    for (size_t i = 0; i < params.size(); i++) bindings.set(params[i], typeRefOf(arena, actual.args[i]));
    IrTypeNamed out;
    out.name = conformance.contractName;
    for (const TypeRef& arg : conformance.typeArgs) out.args.push_back(IrTypes::resolve(arena, substituteMemberType(arena, arg, bindings)));
    return make(arena, std::move(out));
}

std::pair<IrType, IrType> literalFactoryTypes(Arena& arena, const SymbolTable& table, const IrTypeNamed& target, const FunctionSymbol& factory) {
    const IrType& physical = single(factory.params).second;
    const IrTypeArray* array = irAs<IrTypeArray>(physical);
    IrType element = array ? array->element : physical;
    FunctionSymbol copy = factory;
    copy.params = {{"element", element}};
    copy.paramTypeRefs.clear();
    if (!factory.paramTypeRefs.empty()) {
        const TypeRef& first = factory.paramTypeRefs[0];
        const TypeRefArray* written = as<TypeRefArray>(first);
        copy.paramTypeRefs.push_back(written ? written->element : first);
    }
    copy.typeParams = {};
    FunctionSymbol typed = instantiateMember(arena, table, target, copy);
    return {single(typed.params).second, typed.returnType};
}

TypeRef typeRefOf(Arena& arena, const IrType& type) {
    auto all = [&](const std::vector<IrType>& types) {
        std::vector<TypeRef> out;
        for (const IrType& t : types) out.push_back(typeRefOf(arena, t));
        return out;
    };
    switch (type.kind()) {
        // A width writes itself: a named one by its name, an unnamed one as the `Int<N>` it is.
        case IrTypeKind::Integer: {
            const IrTypeInteger& i = irCast<IrTypeInteger>(type);
            if (const char* name = IrTypes::namedWidth(i.bits, i.isSigned)) return namedRef(arena, name);
            return namedRef(arena, i.isSigned ? "Int" : "UInt", {constRef(arena, i.bits)});
        }
        case IrTypeKind::Double: return namedRef(arena, "Double");
        case IrTypeKind::String: return namedRef(arena, "String");
        case IrTypeKind::Bool: return namedRef(arena, "Bool");
        case IrTypeKind::Unit: return namedRef(arena, "Unit");
        case IrTypeKind::Nothing: return namedRef(arena, "Nothing");
        case IrTypeKind::Char: return namedRef(arena, "Char");
        case IrTypeKind::ISize: return namedRef(arena, "ISize");
        case IrTypeKind::USize: return namedRef(arena, "USize");
        case IrTypeKind::Half: return namedRef(arena, "Half");
        case IrTypeKind::Float: return namedRef(arena, "Float");
        case IrTypeKind::Quad: return namedRef(arena, "Quad");
        case IrTypeKind::Vector: return namedRef(arena, irCast<IrTypeVector>(type).name);
        case IrTypeKind::Any: return namedRef(arena, "Any", {}, true);
        case IrTypeKind::Array: {
            const IrTypeArray& a = irCast<IrTypeArray>(type);
            TypeRef element = typeRefOf(arena, a.element);
            if (a.lent) {
                TypeRefNullable* optional = as<TypeRefNullable>(element);
                TypeRef& inner = optional ? optional->inner : element;
                inner = make(arena, TypeRefReference{*a.lent, inner});
            }
            if (a.size) return namedRef(arena, "Array", {element, constRef(arena, *a.size)});
            return make(arena, TypeRefArray{element});
        }
        case IrTypeKind::Map: {
            const IrTypeMap& m = irCast<IrTypeMap>(type);
            TypeRef key = typeRefOf(arena, m.key);
            return make(arena, TypeRefMap{key, typeRefOf(arena, m.value)});
        }
        case IrTypeKind::Set: return make(arena, TypeRefSet{typeRefOf(arena, irCast<IrTypeSet>(type).element)});
        case IrTypeKind::Function: {
            const IrTypeFunction& f = irCast<IrTypeFunction>(type);
            TypeRefFunction out;
            out.params = all(f.params);
            out.ret = typeRefOf(arena, f.ret);
            out.receivers = all(f.receivers);
            out.kind = f.kind;
            out.isEscaping = f.isEscaping;
            out.isInline = f.isInline;
            auto borrow = [&](size_t at, RefKind kind) {
                TypeRef& lent = at < out.params.size() ? out.params[at] : out.receivers[at - out.params.size()];
                lent = make(arena, TypeRefReference{kind, lent});
            };
            for (int32_t i : f.exclusive) borrow((size_t)i, RefKind::MUTABLE);
            for (int32_t i : f.shared) borrow((size_t)i, RefKind::BORROWED);
            return make(arena, std::move(out));
        }
        case IrTypeKind::Task: return namedRef(arena, "Task", {typeRefOf(arena, irCast<IrTypeTask>(type).result)});
        case IrTypeKind::Tuple: {
            const IrTypeTuple& tuple = irCast<IrTypeTuple>(type);
            TypeRefTuple out{all(tuple.elements)};
            for (const auto& [index, kind] : tuple.lent) {
                TypeRef& part = out.elements[(size_t)index];
                TypeRefNullable* optional = as<TypeRefNullable>(part);
                TypeRef& inner = optional ? optional->inner : part;
                inner = make(arena, TypeRefReference{kind, inner});
            }
            return make(arena, std::move(out));
        }
        case IrTypeKind::Variant: return namedRef(arena, "Var", all(irCast<IrTypeVariant>(type).elements));
        case IrTypeKind::Nullable: return make(arena, TypeRefNullable{typeRefOf(arena, irCast<IrTypeNullable>(type).inner)});
        case IrTypeKind::Pointer: {
            const IrTypePointer& p = irCast<IrTypePointer>(type);
            return make(arena, TypeRefPointer{typeRefOf(arena, p.inner), p.mutable_, p.stored ? typeRefOf(arena, p.stored) : TypeRef{}});
        }
        case IrTypeKind::Named: {
            const IrTypeNamed& n = irCast<IrTypeNamed>(type);
            std::vector<TypeRef> args;
            for (size_t index = 0; index < n.args.size(); index++) {
                if (index < n.constArgs.size() && n.constArgs[index]) {
                    args.push_back(constRef(arena, *n.constArgs[index]));
                } else {
                    args.push_back(typeRefOf(arena, n.args[index]));
                }
            }
            return namedRef(arena, n.name, std::move(args));
        }
        default: AZORA_UNREACHABLE();
    }
}

Expr allocatedConstruction(Arena& arena, const SymbolTable& table, const Expr& value) {
    const ExprInferredMember* member = as<ExprInferredMember>(value);
    if (!member || !member->ctorArgs || !member->name.empty()) return value;
    const std::vector<Expr>& args = *member->ctorArgs;
    // A bridge pack cannot be constructed, so `.()` into one is not a construction.
    std::optional<std::string> owner = table.lookupInferredMember(*member);
    if (owner) {
        const StructType* s = table.lookupStruct(*owner);
        if (s && !s->isBridge) return value;
    }
    TypeRef element;
    if (owner && args.empty()) element = namedRef(arena, Intrinsics::ARRAY, {namedRef(arena, *owner)});
    ExprArrayLiteral literal;
    literal.elements = args;
    literal.line = member->line;
    literal.column = member->column;
    literal.length = member->length;
    literal.contextualType = element;
    return make(arena, std::move(literal));
}

}  // namespace azora
