// TypeResolver: : a user `impl
// deref`'s type, source spellings of tuple packs, the builtin String/Array/
// Set/Map methods, and the bounds an operator or member puts on its owner.
#include "semantic/type_resolver.h"

#include "base/collections.h"
#include "base/text.h"

namespace azora {

const IrTypeNamed* TypeResolver::userDerefType(const IrTypeNamed& type) {
    std::optional<std::string> method = table.lookupMethod(type.name, "oper.*");
    if (!method) return nullptr;
    const FunctionSymbol* function = table.lookupFunction(*method);
    const IrTypeNamed* result = function ? irAs<IrTypeNamed>(function->returnType) : nullptr;
    if (!result) return nullptr;
    bool isAny = irEquals(const_cast<IrTypeNamed*>(result), make(arena, IrTypeNamed{"Any"}));
    return result->name != type.name && !isAny ? result : nullptr;
}

std::string TypeResolver::sourcePackTypeName(const std::string& internalName, const OrderedSet<std::string>& visiting /*= {}*/) {
    if (!startsWith(internalName, "__Tuple_") || visiting.contains(internalName)) return internalName;
    const StructType* tuple = table.lookupStruct(internalName);
    if (!tuple) return internalName;
    OrderedSet<std::string> nextVisiting = visiting;
    nextVisiting.add(internalName);
    std::vector<std::string> parts;
    for (const StructField& field : tuple->fields) parts.push_back(sourceTypeName(field.type, nextVisiting));
    return "Tuple<" + join(parts, ", ") + ">";
}

std::string TypeResolver::sourceTypeName(const IrType& type, const OrderedSet<std::string>& visiting) {
    if (const IrTypeNamed* named = irAs<IrTypeNamed>(type)) return sourcePackTypeName(named->name, visiting);
    return toString(type);
}

IrType TypeResolver::resolveStringMethod(const std::string& name, const std::vector<Expr>& args, int32_t line) {
    if (name == "toUpperCase" || name == "toLowerCase" || name == "trim") {
        if (!args.empty()) {
            errors.push_back("line " + str(line) + ": '" + name + "' expects 0 arguments");
            return IrType{};
        }
        return IrTypes::string();
    }
    if (name == "contains" || name == "startsWith" || name == "endsWith") {
        if (args.size() != 1) {
            errors.push_back("line " + str(line) + ": '" + name + "' expects 1 argument");
            return IrType{};
        }
        if (!resolveExpr(args[0])) return IrType{};
        return IrTypes::boolean();
    }
    if (name == "replace") {
        if (args.size() != 2) {
            errors.push_back("line " + str(line) + ": 'replace' expects 2 arguments");
            return IrType{};
        }
        if (!resolveExpr(args[0])) return IrType{};
        if (!resolveExpr(args[1])) return IrType{};
        return IrTypes::string();
    }
    if (name == "split") {
        if (args.size() != 1) {
            errors.push_back("line " + str(line) + ": 'split' expects 1 argument");
            return IrType{};
        }
        if (!resolveExpr(args[0])) return IrType{};
        return make(arena, IrTypeArray{IrTypes::string(), std::nullopt});
    }
    if (name == "indexOf") {
        if (args.size() != 1) {
            errors.push_back("line " + str(line) + ": 'indexOf' expects 1 argument");
            return IrType{};
        }
        if (!resolveExpr(args[0])) return IrType{};
        return IrTypes::intType();
    }
    errors.push_back("line " + str(line) + ": no method '" + name + "' on String");
    return IrType{};
}

/** Whether [value] can be looked for in [array], whose elements are compared with it by their `==`: errors say why not. */
bool TypeResolver::resolveLookup(const Expr& value, const IrTypeArray& array, int32_t line) {
    size_t before = errors.size();
    if (!resolveElement(value, array.element, "look for", "in an array", line) || errors.size() > before) return false;
    return (bool)resolveBinaryType(TokenType::EQUAL_EQUAL, array.element, array.element, line);
}

/** The type of [value], put into a collection of [element]: one it cannot hold is refused. [verb] and [into] say how. */
IrType TypeResolver::resolveElement(const Expr& value, const IrType& element, const char* verb, const char* into, int32_t line) {
    seedExpectedValue(value, element);
    IrType type = resolveExpr(value);
    if (!type) return IrType{};
    if (!isCompatible(element, adoptLiteralType(value, type, element))) {
        errors.push_back("line " + str(line) + ": cannot " + verb + " " + toString(type) + " " + into + " of " + toString(element));
    }
    const IrTypeInteger* integer = irAs<IrTypeInteger>(element);
    std::optional<int64_t> literal = untypedIntLiteral(value);
    if (integer && literal && !integerLiteralFits(*literal, *integer)) {
        errors.push_back("line " + str(line) + ": array element " + str(*literal) + " does not fit " + toString(element));
    }
    return type;
}

IrType TypeResolver::resolveArrayMethod(const std::string& name, const std::vector<Expr>& args, const IrTypeArray& arrType, int32_t line) {
    if (name == "fill") {
        // `arr().fill<T>(count)` - pre-allocates `count` slots; returns the array.
        if (args.size() != 1) {
            errors.push_back("line " + str(line) + ": 'fill' expects 1 argument");
            return IrType{};
        }
        if (!resolveExpr(args[0])) return IrType{};
        return const_cast<IrTypeArray*>(&arrType);
    }
    if (name == "add") {
        if (args.size() != 1) {
            errors.push_back("line " + str(line) + ": 'add' expects 1 argument");
            return IrType{};
        }
        IrType added = resolveElement(args[0], arrType.element, "add", "to array", line);
        if (!added) return IrType{};
        // The array owns what it holds: adding a value gives it away.
        checkByValueTransfer(args[0], added, line);
        return IrTypes::unit();
    }
    if (name == "insert") {
        if (args.size() != 2) {
            errors.push_back("line " + str(line) + ": 'insert' expects 2 arguments");
            return IrType{};
        }
        if (!resolveExpr(args[0])) return IrType{};
        IrType inserted = resolveElement(args[1], arrType.element, "insert", "into array", line);
        if (!inserted) return IrType{};
        checkByValueTransfer(args[1], inserted, line);
        return IrTypes::unit();
    }
    if (name == "remove" || name == "removeAt") {
        if (args.size() != 1) {
            errors.push_back("line " + str(line) + ": 'remove' expects 1 argument");
            return IrType{};
        }
        if (!resolveExpr(args[0])) return IrType{};
        return name == "removeAt" ? arrType.element : IrTypes::unit();
    }
    if (name == "removeFirst" || name == "removeLast" || name == "pop") {
        if (!args.empty()) {
            errors.push_back("line " + str(line) + ": '" + name + "' expects no arguments");
            return IrType{};
        }
        return arrType.element;
    }
    if (name == "clear") {
        if (!args.empty()) {
            errors.push_back("line " + str(line) + ": 'clear' expects no arguments");
            return IrType{};
        }
        return IrTypes::unit();
    }
    if (name == "contains" || name == "indexOf") {
        if (args.size() != 1) {
            errors.push_back("line " + str(line) + ": '" + name + "' expects 1 argument");
            return IrType{};
        }
        if (!resolveLookup(args[0], arrType, line)) return IrType{};
        return name == "contains" ? IrTypes::boolean() : IrTypes::intType();
    }
    // A member declared as a property on the aggregate is read without
    // parentheses, so say that rather than "no method".
    if (declaredAggregateProperty(const_cast<IrTypeArray*>(&arrType), name)) {
        errors.push_back("line " + str(line) + ": property '" + name + "' must be accessed without parentheses");
    } else {
        errors.push_back("line " + str(line) + ": no method '" + name + "' on array");
    }
    return IrType{};
}

IrType TypeResolver::resolveBuiltinMethod(const Expr& receiver, const IrType& receiverType, const std::string& name, const std::vector<Expr>& args, int32_t line) {
    if (const IrTypeArray* array = irAs<IrTypeArray>(receiverType)) return resolveArrayMethod(name, args, *array, line);
    if (const IrTypeSet* set = irAs<IrTypeSet>(receiverType)) return resolveSetMethod(name, args, *set, line);
    if (const IrTypeMap* map = irAs<IrTypeMap>(receiverType)) return resolveMapMethod(name, args, *map, line);
    if (irIs<IrTypeString>(receiverType)) return resolveStringMethod(name, args, line);
    // `Channel` methods: `send`/`close` -> Unit, `receive` -> the element (typed as Any).
    const IrTypeNamed* named = irAs<IrTypeNamed>(receiverType);
    if (named && named->name == "Channel") {
        if (name == "send" || name == "close") return IrTypes::unit();
        if (name == "receive") return IrTypes::any();
        errors.push_back("line " + str(line) + ": no method '" + name + "' on Channel");
        return IrType{};
    }
    // An erased generic is `Any`, and which concrete type it will be is not
    // known here - `value.display(formatter)` inside `format<T>` is the case
    // that matters. Property access on `Any` already defers to runtime and so
    // does comparison; a method call has to, on the same grounds, and the
    // interpreter dispatches it from the `__type` the value carries.
    if (irEquals(receiverType, IrTypes::any())) {
        for (const Expr& arg : args) resolveExpr(arg);
        return IrTypes::any();
    }
    // `2.scale(7)` - the receiver call. `scale` is not a method on Int; it is a
    // callable whose contextual receiver the target supplies. This is the same
    // spelling an extension method uses, and it reads the same way, which is
    // why a receiver is written here rather than passed as a leading argument.
    const VariableSymbol* variable = table.lookupVariable(name);
    const IrTypeFunction* callable = variable ? irAs<IrTypeFunction>(variable->type) : nullptr;
    if (callable && callable->receivers.size() == 1) {
        if (callable->exclusive.contains((int32_t)callable->params.size())) {
            checkValueMutable(receiver, line, "call '" + name + "', which changes its receiver,");
        }
        return resolveCallableArguments(name, *callable, args, line, {receiverType});
    }
    if (named && !requireTestCaller(named->name + "_" + name, line, named->name + "." + name)) return IrType{};
    errors.push_back("line " + str(line) + ": no method '" + name + "' on " + toString(receiverType));
    return IrType{};
}

IrType TypeResolver::resolveSetMethod(const std::string& name, const std::vector<Expr>& args, const IrTypeSet& set, int32_t line) {
    if (name == "add" || name == "remove" || name == "contains") {
        if (args.size() != 1) {
            errors.push_back("line " + str(line) + ": '" + name + "' expects 1 argument");
            return IrType{};
        }
        const char* into = name == "remove" ? "from a set" : name == "add" ? "to a set" : "in a set";
        IrType element = resolveElement(args[0], set.element, name == "contains" ? "look for" : name.c_str(), into, line);
        if (!element) return IrType{};
        if (name == "add") checkByValueTransfer(args[0], element, line);
        return IrTypes::boolean();
    }
    if (name == "clear") {
        if (!args.empty()) {
            errors.push_back("line " + str(line) + ": 'clear' expects 0 arguments");
            return IrType{};
        }
        return IrTypes::unit();
    }
    if (declaredAggregateProperty(make(arena, IrTypeSet{IrTypes::any()}), name)) {
        errors.push_back("line " + str(line) + ": property '" + name + "' must be accessed without parentheses");
    } else {
        errors.push_back("line " + str(line) + ": no method '" + name + "' on set");
    }
    return IrType{};
}

IrType TypeResolver::resolveMapMethod(const std::string& name, const std::vector<Expr>& args, const IrTypeMap& map, int32_t line) {
    if (name == "get") {
        if (args.size() != 1) {
            errors.push_back("line " + str(line) + ": 'get' expects 1 argument");
            return IrType{};
        }
        resolveExpr(args[0]);
        return map.value;
    }
    if (name == "put") {
        if (args.size() != 2) {
            errors.push_back("line " + str(line) + ": 'put' expects 2 arguments");
            return IrType{};
        }
        if (IrType key = resolveExpr(args[0])) checkByValueTransfer(args[0], key, line);
        if (IrType value = resolveExpr(args[1])) checkByValueTransfer(args[1], value, line);
        return IrTypes::unit();
    }
    if (name == "containsKey") {
        if (args.size() != 1) {
            errors.push_back("line " + str(line) + ": 'containsKey' expects 1 argument");
            return IrType{};
        }
        resolveExpr(args[0]);
        return IrTypes::boolean();
    }
    if (name == "clear") {
        if (!args.empty()) {
            errors.push_back("line " + str(line) + ": 'clear' expects 0 arguments");
            return IrType{};
        }
        return IrTypes::unit();
    }
    if (declaredAggregateProperty(const_cast<IrTypeMap*>(&map), name)) {
        errors.push_back("line " + str(line) + ": property '" + name + "' must be accessed without parentheses");
    } else {
        errors.push_back("line " + str(line) + ": no method '" + name + "' on map");
    }
    return IrType{};
}

void TypeResolver::checkOperatorUse(const std::string& name, const std::string& mangled, const IrType& operand, int32_t line,
                                      const Expr& operandExpr /*= Expr{}*/, const IrType& receiver /*= IrType{}*/,
                                      const Expr& receiverExpr /*= Expr{}*/) {
    const FunctionSymbol* func = table.lookupFunction(mangled);
    if (!func) return;
    // What an operator takes by value it owns, as a call does.
    if (operandExpr && !func->exclusiveParams.contains(1) && !func->sharedParams.contains(1)) checkArgumentTransfer(operandExpr, operand, *func, 1, line);
    if (const IrTypeNamed* named = irAs<IrTypeNamed>(receiver)) rememberOperator(receiverExpr, *named, *func);
    const Expr& clause = func->whereClause;
    if (!clause) return;
    if (const IrTypeNamed* named = irAs<IrTypeNamed>(receiver)) checkOwnerBound(name, *named, *func, receiverExpr, line);
    if (func->typeParams.empty()) return;
    // Parameter 0 is the receiver; the operand is the one after it.
    if (func->paramTypeRefs.size() < 2) return;
    const TypeRef& pattern = func->paramTypeRefs[1];
    if (!pattern) return;
    Bindings bindings;
    OrderedSet<std::string> typeParamSet;
    for (const std::string& p : func->typeParams) typeParamSet.add(p);
    unifyTypeArguments(pattern, operand, typeParamSet, bindings);
    if (!bindings.empty()) checkMemberConstraints(name, func->typeParams, clause, bindings, line);
    if (operandExpr) {
        checkPassedOn(name, func->typeParams, clause, {PassedArgument{pattern, operandExpr, operand}}, concretelyBound(func->typeParams, bindings), line,
                      false);
    }
}

void TypeResolver::checkSpecOwnerBound(const std::string& name, const IrTypeNamed& receiver, const Expr& clause, const Expr& receiverExpr,
                                       int32_t line) {
    if (!clause) return;
    const SpecSymbol* spec = table.lookupSpec(receiver.name);
    if (!spec) return;
    const std::vector<std::string>& specParams = spec->typeParams;
    std::vector<std::string> params;
    for (const std::string& p : specParams) {
        if (clauseMentions(clause, p)) params.push_back(p);
    }
    if (params.empty()) return;
    TypeRefNamed patternNamed;
    patternNamed.name = receiver.name;
    for (const std::string& p : specParams) patternNamed.args.push_back(make(arena, TypeRefNamed{p}));
    TypeRef pattern = make(arena, std::move(patternNamed));
    Bindings bindings;
    OrderedSet<std::string> paramSet;
    for (const std::string& p : params) paramSet.add(p);
    IrType receiverType = const_cast<IrTypeNamed*>(&receiver);
    unifyTypeArguments(pattern, receiverType, paramSet, bindings);
    if (!bindings.empty()) checkMemberConstraints(name, params, clause, bindings, line);
    if (receiverExpr) {
        checkPassedOn(name, params, clause, {PassedArgument{pattern, receiverExpr, receiverType}}, concretelyBound(params, bindings), line, false);
    }
}

void TypeResolver::checkOwnerBound(const std::string& name, const IrTypeNamed& receiver, const FunctionSymbol& func, const Expr& receiverExpr,
                                   int32_t line) {
    const Expr& clause = func.whereClause;
    if (!clause) return;
    const StructType* owner = table.lookupStruct(receiver.name);
    if (!owner) return;
    const std::vector<std::string>& ownerParams = owner->typeParams;
    std::vector<std::string> params;
    for (const std::string& p : ownerParams) {
        if (!contains(func.typeParams, p) && clauseMentions(clause, p)) params.push_back(p);
    }
    if (params.empty()) return;
    TypeRef pattern = unborrowed(func.paramTypeRefs.empty() ? TypeRef{} : func.paramTypeRefs.front());
    const TypeRefNamed* written = as<TypeRefNamed>(pattern);
    if (!written || written->args.empty()) {
        TypeRefNamed patternNamed;
        patternNamed.name = receiver.name;
        for (const std::string& p : ownerParams) patternNamed.args.push_back(make(arena, TypeRefNamed{p}));
        pattern = make(arena, std::move(patternNamed));
    }
    Bindings bindings;
    OrderedSet<std::string> paramSet;
    for (const std::string& p : params) paramSet.add(p);
    IrType receiverType = const_cast<IrTypeNamed*>(&receiver);
    unifyTypeArguments(pattern, receiverType, paramSet, bindings);
    if (!bindings.empty()) checkMemberConstraints(name, params, clause, bindings, line);
    if (receiverExpr) {
        checkPassedOn(name, params, clause, {PassedArgument{pattern, receiverExpr, receiverType}}, concretelyBound(params, bindings), line, false);
    }
}

}  // namespace azora
