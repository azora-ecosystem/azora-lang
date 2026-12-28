// The symbol table (see symbol_table.h).
#include "semantic/symbol_table.h"

#include "base/failure.h"
#include "base/text.h"

#include <algorithm>
#include <deque>

namespace azora {

namespace {

const char* const ORDER = "Order";
const char* const PARTIAL_ORDER = "PartialOrder";

template <class V>
const V* lookupScoped(const OrderedMap<std::string, std::shared_ptr<V>>& map, const std::string& name) {
    if (const std::shared_ptr<V>* found = map.get(name)) return found->get();
    if (contains(name, "__")) {
        if (const std::shared_ptr<V>* found = map.get(substringAfterLast(name, "__"))) return found->get();
    }
    return nullptr;
}

bool sameTypeArgs(const std::vector<TypeRef>& a, const std::vector<TypeRef>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++) {
        if (!sameTypeRef(a[i], b[i])) return false;
    }
    return true;
}

template <class V>
std::vector<std::string> keysOf(const OrderedMap<std::string, V>& map) {
    std::vector<std::string> out;
    out.reserve(map.size());
    for (const auto& [key, _] : map) out.push_back(key);
    return out;
}

}  // namespace

// -- Functions (global) -------------------------------------------------------------

void SymbolTable::indexTails(const std::string& name) {
    size_t at = name.find("__");
    while (at != std::string::npos) {
        functionsByTail.emplace(name.substr(at), name);
        at = name.find("__", at + 1);
    }
}

void SymbolTable::defineFunction(FunctionSymbol symbol) {
    if (functions.contains(symbol.name)) fail("Function '" + symbol.name + "' already defined");
    std::string name = symbol.name;
    functions.set(name, std::make_shared<FunctionSymbol>(std::move(symbol)));
    indexTails(name);
}

void SymbolTable::defineFunctionAlias(const std::string& alias, FunctionSymbol symbol) {
    if (functions.contains(alias)) fail("Function '" + alias + "' already defined");
    functions.set(alias, std::make_shared<FunctionSymbol>(std::move(symbol)));
    indexTails(alias);
}

void SymbolTable::nameStaticsOfAliases() {
    std::vector<std::pair<std::string, FunctionSymbol>> named;
    for (const auto& [alias, target] : aliases) {
        const TypeRefNamed* type = as<TypeRefNamed>(target);
        if (!type || !type->args.empty() || type->name == alias) continue;
        std::string prefix = type->name + "__";
        for (const auto& [name, function] : functions) {
            if (startsWith(name, prefix) && !functions.contains(alias + name.substr(type->name.size()))) {
                named.emplace_back(alias + name.substr(type->name.size()), *function);
            }
        }
    }
    for (auto& [name, function] : named) defineFunctionAlias(name, std::move(function));
}

const FunctionSymbol* SymbolTable::lookupTypeStatic(const std::string& owner, const std::string& name) const {
    std::string local = owner + "__" + name;
    if (const FunctionSymbol* direct = lookupFunction(local)) return direct;
    auto tail = functionsByTail.find("__" + local);
    return tail == functionsByTail.end() ? nullptr : lookupFunction(tail->second);
}

const FunctionSymbol* SymbolTable::lookupFunction(const std::string& name) const {
    const std::shared_ptr<FunctionSymbol>* found = functions.get(name);
    return found ? found->get() : nullptr;
}

const FunctionSymbol* SymbolTable::staticProperty(const std::string& name) const {
    const FunctionSymbol* found = lookupFunction(name);
    return found && found->memberCallStyle == MemberCallStyle::PROPERTY && found->params.empty() ? found : nullptr;
}

std::optional<std::string> SymbolTable::inferredStaticValue(const std::string& owner, const std::string& name) const {
    if (scopes.empty()) return std::nullopt;
    const VariableScope& globals = scopes.front();
    std::string direct = owner + "__" + name;
    if (globals.contains(direct)) return direct;
    std::string suffix = "__" + substringAfterLast(owner, "__") + "__" + name;
    for (const auto& [key, _] : globals) {
        if (endsWith(key, suffix)) return key;
    }
    std::optional<std::string> function = inferredStatic(owner, name);
    return function && staticProperty(*function) ? function : std::nullopt;
}

std::optional<std::string> SymbolTable::inferredStatic(const std::string& owner, const std::string& name) const {
    std::string direct = owner + "__" + name;
    if (functions.contains(direct)) return direct;
    auto tail = functionsByTail.find("__" + substringAfterLast(owner, "__") + "__" + name);
    if (tail == functionsByTail.end()) return std::nullopt;
    return tail->second;
}

void SymbolTable::markFunctionReactive(const std::string& name) {
    const FunctionSymbol* found = lookupFunction(name);
    std::string canonical = found ? found->name : name;
    for (auto& [key, value] : functions) {
        if (value->name != canonical) continue;
        FunctionSymbol copy = *value;
        copy.isReactive = true;
        value = std::make_shared<FunctionSymbol>(std::move(copy));
    }
}

std::vector<std::string> SymbolTable::allFunctionNames() const { return keysOf(functions); }

// -- Structs, enums, error sets, slots -------------------------------------------------

void SymbolTable::defineStruct(StructType structType) {
    if (structs.contains(structType.name)) fail("Struct '" + structType.name + "' already defined");
    std::string name = structType.name;
    structs.set(name, std::make_shared<StructType>(std::move(structType)));
}

const StructType* SymbolTable::lookupStruct(const std::string& name) const { return lookupScoped(structs, name); }

std::vector<std::string> SymbolTable::allStructNames() const { return keysOf(structs); }

void SymbolTable::defineEnum(const std::string& name, std::vector<std::string> variants) {
    if (enums.contains(name)) fail("Enum '" + name + "' already defined");
    enums.set(name, std::make_shared<std::vector<std::string>>(std::move(variants)));
}

const std::vector<std::string>* SymbolTable::lookupEnum(const std::string& name) const { return lookupScoped(enums, name); }

void SymbolTable::defineEnumValues(const std::string& name, EnumValues values) {
    enumValues.set(name, std::make_shared<EnumValues>(std::move(values)));
}

const EnumValues* SymbolTable::lookupEnumValues(const std::string& name) const { return lookupScoped(enumValues, name); }

void SymbolTable::defineFail(const std::string& name, std::vector<std::string> variants) {
    if (fails.contains(name)) fail("Error-set '" + name + "' already defined");
    fails.set(name, std::make_shared<std::vector<std::string>>(std::move(variants)));
}

const std::vector<std::string>* SymbolTable::lookupFail(const std::string& name) const { return lookupScoped(fails, name); }

void SymbolTable::defineSlot(const std::string& name, SlotVariants variants) {
    slots.set(name, std::make_shared<SlotVariants>(std::move(variants)));
}

const SlotVariants* SymbolTable::lookupSlot(const std::string& name) const { return lookupScoped(slots, name); }

std::string SymbolTable::canonicalTypeName(const std::string& name) const {
    if (isDeclaredType(name)) return name;
    std::string bare = substringAfterLast(name, "__");
    return (bare != name && isDeclaredType(bare)) ? bare : name;
}

bool SymbolTable::isDeclaredType(const std::string& name) const {
    return structs.contains(name) || enums.contains(name) || slots.contains(name) || fails.contains(name);
}

// -- Impl methods ------------------------------------------------------------------

void SymbolTable::defineMethod(const std::string& typeName, const std::string& methodName, const std::string& funcName) {
    methods.getOrPut(typeName, {}).set(methodName, funcName);
}

std::optional<std::string> SymbolTable::lookupMethod(const std::string& typeName, const std::string& methodName) const {
    const OrderedMap<std::string, std::string>* table = methods.get(typeName);
    if (!table) return std::nullopt;
    const std::string* found = table->get(methodName);
    if (!found) return std::nullopt;
    return *found;
}

bool SymbolTable::castLends(const IrType& found) const {
    const IrTypeNamed* named = irAs<IrTypeNamed>(found);
    return !IrTypes::isNumeric(found) && !irIs<IrTypeChar>(found) && !irIs<IrTypeBool>(found) && !irIs<IrTypeString>(found) &&
           !irIs<IrTypeVector>(found) && !(named && lookupEnum(named->name));
}

std::optional<std::string> SymbolTable::castMethod(const std::string& owner, const std::string& member, const std::string& target) const {
    std::optional<std::string> found = lookupMethod(owner, member + "@" + target);
    return found ? found : lookupMethod(owner, member);
}

std::vector<std::string> SymbolTable::methodOwners() const { return keysOf(methods); }

std::optional<std::string> SymbolTable::lookupUnaryOperator(const std::string& typeName, const std::string& operName) const {
    return lookupMethod(typeName, operName);
}

std::optional<std::string> SymbolTable::lookupOperator(const std::string& typeName, const std::string& operName,
                                                       const std::optional<std::string>& operandKey,
                                                       const std::optional<LiteralOperand>& literal) const {
    const OrderedMap<std::string, std::string>* table = methods.get(typeName);
    if (!table) return std::nullopt;
    if (operandKey) {
        if (const std::string* found = table->get(operName + "@" + *operandKey)) return *found;
    }
    std::string prefix = operName + "@";
    std::vector<std::string> candidates;
    for (const auto& [key, _] : *table) {
        if (startsWith(key, prefix)) candidates.push_back(key);
    }
    if (literal) {
        std::vector<std::string> operands;
        for (const std::string& c : candidates) operands.push_back(removePrefix(c, prefix));
        if (std::optional<std::string> reading = literalReading(operands, *literal)) {
            const std::string* found = table->get(prefix + *reading);
            if (!found) return std::nullopt;
            return *found;
        }
    }
    if (const std::string* bare = table->get(operName)) {
        if (!isUnaryMember(*bare)) return *bare;
    }
    if (candidates.empty()) return std::nullopt;
    std::vector<std::string> generic;
    for (const std::string& c : candidates) {
        if (!isKnownType(removePrefix(c, prefix))) generic.push_back(c);
    }
    std::string chosen;
    if (generic.size() == 1) {
        chosen = generic[0];
    } else if (candidates.size() == 1) {
        chosen = candidates[0];
    } else {
        return std::nullopt;
    }
    const std::string* found = table->get(chosen);
    if (!found) return std::nullopt;
    return *found;
}

std::optional<std::pair<std::string, std::string>> SymbolTable::lookupLiteralReceiverOperator(const std::string& operName,
                                                                                              const std::string& operandKey,
                                                                                              LiteralOperand literal) const {
    std::string member = operName + "@" + operandKey;
    std::vector<std::string> owners;
    for (const auto& [owner, table] : methods) {
        // A `bridge` operator registers its name and no function: built-in arithmetic answers it.
        const std::string* function = table.get(member);
        if (function && lookupFunction(*function) && IrTypes::isPrimitiveName(owner) && IrTypes::isNumeric(IrTypes::fromName(owner))) {
            owners.push_back(owner);
        }
    }
    std::optional<std::string> owner = literalReading(owners, literal);
    if (!owner) return std::nullopt;
    std::optional<std::string> found = lookupMethod(*owner, member);
    if (!found) return std::nullopt;
    return std::make_pair(*owner, *found);
}

std::optional<std::string> SymbolTable::literalReading(const std::vector<std::string>& typeNames, LiteralOperand literal) const {
    OrderedMap<std::string, IrType> types;
    for (const std::string& name : typeNames) {
        if (IrTypes::isPrimitiveName(name)) types.set(name, IrTypes::fromName(name));
    }
    IrType preferred = literal == LiteralOperand::INTEGER ? IrTypes::defaultInt() : IrTypes::defaultFloat();
    for (const auto& [name, type] : types) {
        if (irEquals(type, preferred)) return name;
    }
    std::vector<std::string> integers;
    std::vector<std::string> reals;
    for (const auto& [name, type] : types) {
        if (IrTypes::isInteger(type)) integers.push_back(name);
        if (IrTypes::isFloat(type)) reals.push_back(name);
    }
    const std::vector<std::string>& tier =
        literal == LiteralOperand::INTEGER ? (integers.empty() ? reals : integers) : reals;
    if (tier.size() == 1) return tier[0];
    return std::nullopt;
}

bool SymbolTable::isUnaryMember(const std::string& mangled) const {
    const FunctionSymbol* f = lookupFunction(mangled);
    return f && f->params.size() == 1;
}

bool SymbolTable::isKnownType(const std::string& name) const {
    return structs.contains(name) || enums.contains(name) || specs.contains(name) || name == "Self" || IrTypes::isPrimitiveName(name);
}

std::optional<std::string> SymbolTable::lookupUniversalInfix(const std::string& methodName) const {
    const std::string* found = universalInfix.get(methodName);
    if (!found) return std::nullopt;
    return *found;
}

// -- Specs, decorators, conformances ---------------------------------------------------

void SymbolTable::defineSpec(const std::string& name, std::vector<std::string> methodNames, std::optional<SpecCallback> callback,
                             std::vector<std::string> typeParams, OrderedMap<std::string, IrType> propTypes,
                             OrderedMap<std::string, SpecMethodSig> methodSigs, std::vector<std::string> parentNames,
                             std::vector<std::string> requiredSpecs, bool isBridge, std::vector<TypeRef> parents,
                             OrderedMap<std::string, TypeRef> typeDefaults) {
    SpecSymbol symbol;
    symbol.methodNames = std::move(methodNames);
    symbol.callback = std::move(callback);
    symbol.isDecorator = false;
    symbol.typeParams = std::move(typeParams);
    symbol.propTypes = std::move(propTypes);
    symbol.methodSigs = std::move(methodSigs);
    symbol.parentNames = std::move(parentNames);
    symbol.parents = std::move(parents);
    symbol.requiredSpecs = std::move(requiredSpecs);
    symbol.isBridge = isBridge;
    symbol.typeDefaults = std::move(typeDefaults);
    specs.set(name, std::make_shared<SpecSymbol>(std::move(symbol)));
}

const SpecMethodSig* SymbolTable::lookupSpecMethod(const std::string& specName, const std::string& methodName) const {
    for (const std::string& name : specAndAncestors(specName)) {
        if (const SpecSymbol* spec = lookupSpec(name)) {
            if (const SpecMethodSig* sig = spec->methodSigs.get(methodName)) return sig;
        }
    }
    return nullptr;
}

std::vector<std::string> SymbolTable::specAndAncestors(const std::string& specName) const {
    std::vector<std::string> order;
    OrderedSet<std::string> seen;
    std::deque<std::string> queue{specName};
    while (!queue.empty()) {
        std::string name = queue.front();
        queue.pop_front();
        if (!seen.add(name)) continue;
        order.push_back(name);
        if (const SpecSymbol* spec = lookupSpec(name)) {
            for (const std::string& parent : spec->parentNames) queue.push_back(parent);
        }
    }
    return order;
}

const IrType* SymbolTable::lookupSpecProp(const std::string& specName, const std::string& propName) const {
    for (const std::string& name : specAndAncestors(specName)) {
        if (const SpecSymbol* spec = lookupSpec(name)) {
            if (const IrType* type = spec->propTypes.get(propName)) return type;
        }
    }
    return nullptr;
}

void SymbolTable::defineDecorator(const std::string& name, const OrderedSet<DecoTarget>& targets,
                                  const std::vector<DecoratorBinding>& bindings, bool isBridge) {
    SpecSymbol symbol;
    symbol.isDecorator = true;
    symbol.decoratorTargets = targets;
    symbol.decoratorBindings = bindings;
    symbol.isBridge = isBridge;
    specs.set(name, std::make_shared<SpecSymbol>(std::move(symbol)));
}

bool SymbolTable::defineConformance(const TraitConformance& conformance) {
    for (const TraitConformance& c : conformances) {
        if (c.typeName == conformance.typeName && c.contractName == conformance.contractName &&
            sameTypeArgs(c.typeArgs, conformance.typeArgs)) {
            return false;
        }
    }
    conformances.push_back(conformance);
    // A total order is a partial one: an `Order` type is `PartialOrder` without writing it.
    if (!conformance.isDecorator && substringAfterLast(conformance.contractName, "__") == ORDER) {
        std::string partial = removeSuffix(conformance.contractName, ORDER) + PARTIAL_ORDER;
        bool present = false;
        for (const TraitConformance& c : conformances) {
            if (c.typeName == conformance.typeName && substringAfterLast(c.contractName, "__") == PARTIAL_ORDER) present = true;
        }
        if (!present) {
            TraitConformance implied;
            implied.typeName = conformance.typeName;
            implied.contractName = partial;
            implied.implTypeParams = conformance.implTypeParams;
            implied.condition = conformance.condition;
            conformances.push_back(std::move(implied));
        }
    }
    return true;
}

bool SymbolTable::implements(const std::string& typeName, const std::string& contractName,
                             const std::vector<TypeRef>& typeArgs) const {
    for (const TraitConformance& c : conformances) {
        if (c.typeName == typeName && c.contractName == contractName && sameTypeArgs(c.typeArgs, typeArgs)) return true;
    }
    return false;
}

bool SymbolTable::conformsTo(const std::string& typeName, const std::string& contractName) const {
    for (const TraitConformance& c : conformances) {
        if (c.typeName == typeName && c.contractName == contractName) return true;
    }
    return false;
}

bool SymbolTable::extendsClone(const std::string& spec) const {
    if (!lookupSpec(spec)) return false;
    std::vector<std::string> all = specAndAncestors(spec);
    return std::find(all.begin(), all.end(), "Clone") != all.end();
}

bool SymbolTable::isClonable(const IrType& type) const {
    switch (type.kind()) {
        case IrTypeKind::Array: return isClonable(irCast<IrTypeArray>(type).element);
        case IrTypeKind::Set: return isClonable(irCast<IrTypeSet>(type).element);
        case IrTypeKind::Map: return isClonable(irCast<IrTypeMap>(type).key) && isClonable(irCast<IrTypeMap>(type).value);
        case IrTypeKind::Tuple:
            for (const IrType& e : irCast<IrTypeTuple>(type).elements) {
                if (!isClonable(e)) return false;
            }
            return true;
        case IrTypeKind::Nullable: return isClonable(irCast<IrTypeNullable>(type).inner);
        case IrTypeKind::Named: {
            const std::string& name = irCast<IrTypeNamed>(type).name;
            return conformsTo(name, "Clone") || (!lookupStruct(name) && !lookupEnum(name) && !lookupSlot(name));
        }
        default: return true;
    }
}

std::vector<std::string> SymbolTable::specNames() const { return keysOf(specs); }

const SpecSymbol* SymbolTable::lookupSpec(const std::string& name) const {
    const std::shared_ptr<SpecSymbol>* found = specs.get(name);
    return found ? found->get() : nullptr;
}

// -- What the resolver decided -----------------------------------------------------------

std::optional<std::string> SymbolTable::lookupInferredMember(const ExprInferredMember& member) const {
    auto found = inferredMembers.find(member.site);
    if (found == inferredMembers.end()) return std::nullopt;
    return found->second;
}

TypeRef SymbolTable::lookupInferredConstruction(const ExprInferredMember& member) const {
    auto found = inferredConstructions.find(member.site);
    return found == inferredConstructions.end() ? TypeRef{} : found->second;
}

TypeRef SymbolTable::lookupRangeBounds(const Expr& range) const {
    auto found = rangeBounds.find(structuralKey(range));
    return found == rangeBounds.end() ? TypeRef{} : found->second;
}

TypeRef SymbolTable::lookupWalkStride(const Expr& range) const {
    auto found = walkStrides.find(structuralKey(range));
    return found == walkStrides.end() ? TypeRef{} : found->second;
}

ExprCall* SymbolTable::inferredConstructionCall(Arena& arena, const ExprInferredMember& expr) const {
    if (!expr.name.empty()) return nullptr;
    if (!expr.ctorArgs) return nullptr;
    std::optional<std::string> owner = lookupInferredMember(expr);
    if (!owner) return nullptr;
    std::vector<TypeRef> typeArgs;
    if (const TypeRefNamed* n = as<TypeRefNamed>(lookupInferredConstruction(expr))) typeArgs = n->args;
    ExprCall call;
    call.callee = *owner;
    call.args = *expr.ctorArgs;
    call.line = expr.line;
    call.column = expr.column;
    call.length = u16len(*owner);
    call.typeArgs = std::move(typeArgs);
    return make(arena, std::move(call));
}

IrType SymbolTable::lookupLambdaType(const ExprLambda& lambda) const {
    auto found = lambdaTypes.find(lambda.site);
    return found == lambdaTypes.end() ? IrType{} : found->second;
}

void SymbolTable::defineInlineTarget(const ExprLambda& block, const std::string& owner, const std::string& name, const std::string& function) {
    auto [known, added] = inlineTargets.emplace(block.site, InlineTarget{owner, name, function});
    if (!added && known->second.function != function) known->second.shared = true;
}

const SymbolTable::InlineTarget* SymbolTable::lookupInlineTarget(const ExprLambda& block) const {
    auto found = inlineTargets.find(block.site);
    return found == inlineTargets.end() ? nullptr : &found->second;
}

const SymbolTable::BlockLeave* SymbolTable::lookupBlockLeave(const ExprLambda& block) const {
    auto found = blockLeaves.find(block.site);
    return found == blockLeaves.end() ? nullptr : &found->second;
}

std::optional<std::string> SymbolTable::throughTypeAlias(const std::string& name) const {
    // From the end: a library type's name has separators of its own, its module's.
    for (size_t at = name.rfind("__"); at != std::string::npos && at > 0; at = name.rfind("__", at - 1)) {
        std::string owner = name.substr(0, at);
        const TypeRef* alias = lookupAlias(owner);
        const TypeRefNamed* target = alias ? as<TypeRefNamed>(*alias) : nullptr;
        if (target && target->name != owner) return target->name + name.substr(at);
    }
    return std::nullopt;
}

IrType SymbolTable::lookupBranchSpec(const ExprIfExpr& choice) const {
    auto found = branchSpecs.find(&choice);
    return found == branchSpecs.end() ? IrType{} : found->second;
}

const SymbolTable::LateBinding* SymbolTable::lookupLateBinding(const StmtVarDecl& binding) const {
    auto found = lateBindings.find(&binding);
    return found == lateBindings.end() ? nullptr : &found->second;
}

void SymbolTable::carryLateBinding(const Stmt& from, const Stmt& to) {
    const StmtVarDecl* binding = as<StmtVarDecl>(from);
    const LateBinding* holds = binding ? lookupLateBinding(*binding) : nullptr;
    if (holds) defineLateBinding(cast<StmtVarDecl>(to), LateBinding(*holds));
}

void SymbolTable::settleVariable(const VariableSymbol& symbol, const LateBinding& holds) {
    for (size_t i = scopes.size(); i-- > 0;) {
        const std::shared_ptr<VariableSymbol>* found = scopes[i].get(symbol.name);
        if (!found || found->get() != &symbol) continue;
        (*found)->type = holds.type;
        (*found)->declaredRef = holds.ref;
        return;
    }
}

OrderedMap<std::string, CaptureMode> SymbolTable::lookupLambdaCaptures(const ExprLambda& lambda) const {
    auto found = lambdaCaptures.find(lambda.site);
    return found == lambdaCaptures.end() ? OrderedMap<std::string, CaptureMode>{} : found->second;
}

// -- Local variable scopes ------------------------------------------------------------------

void SymbolTable::defineVariable(VariableSymbol symbol) {
    if (scopes.empty()) failWith(FailureKind::NoSuchElement, "ArrayDeque is empty.");
    std::string name = symbol.name;
    auto shared = std::make_shared<VariableSymbol>(std::move(symbol));
    allVariables.push_back(shared);
    scopes.back().set(name, std::move(shared));
}

void SymbolTable::defineVariable(const std::shared_ptr<VariableSymbol>& symbol) {
    if (scopes.empty()) failWith(FailureKind::NoSuchElement, "ArrayDeque is empty.");
    scopes.back().set(symbol->name, symbol);
}

bool sameVariable(const VariableSymbol& a, const VariableSymbol& b) {
    if (a.name != b.name || !irEquals(a.type, b.type) || a.mutable_ != b.mutable_ || !(a.visibility == b.visibility) ||
        a.valueMutable != b.valueMutable || a.hasStorageEffects != b.hasStorageEffects || a.loopVariable != b.loopVariable ||
        a.sharedBorrow != b.sharedBorrow || a.receiver != b.receiver || a.nonNullGeneric != b.nonNullGeneric ||
        a.shownPlace != b.shownPlace || a.payloadOf != b.payloadOf) {
        return false;
    }
    if (bool(a.holds) != bool(b.holds) || (a.holds && !irEquals(a.holds, b.holds))) return false;
    if (bool(a.declaredRef) != bool(b.declaredRef)) return false;
    return !a.declaredRef || sameTypeRef(a.declaredRef, b.declaredRef);
}

OrderedMap<std::string, std::shared_ptr<VariableSymbol>> SymbolTable::visibleVariables() const {
    OrderedMap<std::string, std::shared_ptr<VariableSymbol>> out;
    for (const VariableScope& scope : scopes) {
        for (const auto& [name, symbol] : scope) {
            // An inner binding equal to the outer one it shadows (a capture of
            // it, unchanged) leaves the outer one shown: the snapshot replaces a
            // spelling's binding only with one that differs.
            const std::shared_ptr<VariableSymbol>* shown = out.get(name);
            if (shown && *shown && symbol && sameVariable(**shown, *symbol)) continue;
            out.set(name, symbol);
        }
    }
    return out;
}

void SymbolTable::exportCurrentScope(VariableScope& target) const {
    if (scopes.empty()) return;
    for (const auto& [name, symbol] : scopes.back()) target.set(name, symbol);
}

std::vector<std::string> SymbolTable::allVariableNames() const {
    if (scopes.empty()) return {};
    return keysOf(scopes.front());
}

OrderedSet<std::string> SymbolTable::enclosingVariableNames() const {
    OrderedSet<std::string> out;
    for (size_t i = 0; i + 1 < scopes.size(); i++) {
        for (const auto& [name, _] : scopes[i]) out.add(name);
    }
    return out;
}

bool SymbolTable::isGlobalOnly(const std::string& name) const {
    for (size_t i = scopes.size(); i-- > 0;) {
        if (scopes[i].contains(name)) return i == 0;
    }
    return false;
}

const VariableSymbol* SymbolTable::lookupVariableInCurrentScope(const std::string& name) const {
    if (scopes.empty()) return nullptr;
    const std::shared_ptr<VariableSymbol>* found = scopes.back().get(name);
    return found ? found->get() : nullptr;
}

const VariableSymbol* SymbolTable::lookupVariableInUpperScope(const std::string& name, int32_t depth) const {
    int64_t startIndex = (int64_t)scopes.size() - 1 - depth;
    for (int64_t i = startIndex; i >= 0; i--) {
        if (const std::shared_ptr<VariableSymbol>* found = scopes[(size_t)i].get(name)) return found->get();
    }
    return nullptr;
}

std::optional<int32_t> SymbolTable::variableScopeIndexInUpperScope(const std::string& name, int32_t depth) const {
    int64_t startIndex = (int64_t)scopes.size() - 1 - depth;
    for (int64_t i = startIndex; i >= 0; i--) {
        if (scopes[(size_t)i].contains(name)) return (int32_t)i;
    }
    return std::nullopt;
}

const VariableSymbol* SymbolTable::lookupVariable(const std::string& name) const {
    for (size_t i = scopes.size(); i-- > 0;) {
        if (const std::shared_ptr<VariableSymbol>* found = scopes[i].get(name)) return found->get();
    }
    return nullptr;
}

const VariableSymbol* SymbolTable::lookupLocal(const std::string& name) const {
    for (size_t i = scopes.size(); i-- > 1;) {
        if (const std::shared_ptr<VariableSymbol>* found = scopes[i].get(name)) return found->get();
    }
    return nullptr;
}

std::optional<int32_t> SymbolTable::scopeIndexOf(const VariableSymbol& symbol) const {
    for (size_t i = scopes.size(); i-- > 0;) {
        const std::shared_ptr<VariableSymbol>* found = scopes[i].get(symbol.name);
        if (found && found->get() == &symbol) return (int32_t)i;
    }
    return std::nullopt;
}

std::optional<int32_t> SymbolTable::variableScopeIndex(const std::string& name) const {
    for (size_t i = scopes.size(); i-- > 0;) {
        if (scopes[i].contains(name)) return (int32_t)i;
    }
    return std::nullopt;
}

// -- Dumps ----------------------------------------------------------------------------------

void dumpValue(Dumper& d, const IrType& v, int ind) {
    auto object = [&](const char* name) { d.raw(name); };
    switch (v.kind()) {
        case IrTypeKind::None: d.nil(); return;
        case IrTypeKind::Integer: {
            const IrTypeInteger& t = irCast<IrTypeInteger>(v);
            d.open("IrType.Integer");
            d.field("bits", ind), dumpValue(d, t.bits, ind + 2);
            d.field("signed", ind), dumpValue(d, t.isSigned, ind + 2);
            d.close(ind);
            return;
        }
        case IrTypeKind::String: object("IrType.String"); return;
        case IrTypeKind::Bool: object("IrType.Bool"); return;
        case IrTypeKind::Unit: object("IrType.Unit"); return;
        case IrTypeKind::Nothing: object("IrType.Nothing"); return;
        case IrTypeKind::Char: object("IrType.Char"); return;
        case IrTypeKind::ISize: object("IrType.ISize"); return;
        case IrTypeKind::USize: object("IrType.USize"); return;
        case IrTypeKind::Double: object("IrType.Double"); return;
        case IrTypeKind::Half: object("IrType.Half"); return;
        case IrTypeKind::Float: object("IrType.Float"); return;
        case IrTypeKind::Quad: object("IrType.Quad"); return;
        case IrTypeKind::Any: object("IrType.Any"); return;
        case IrTypeKind::Vector: {
            const IrTypeVector& t = irCast<IrTypeVector>(v);
            d.open("IrType.Vector");
            d.field("element", ind), dumpValue(d, t.element, ind + 2);
            d.field("lanes", ind), dumpValue(d, t.lanes, ind + 2);
            d.close(ind);
            return;
        }
        case IrTypeKind::Array: {
            const IrTypeArray& t = irCast<IrTypeArray>(v);
            d.open("IrType.Array");
            d.field("element", ind), dumpValue(d, t.element, ind + 2);
            d.field("size", ind), dumpValue(d, t.size, ind + 2);
            d.close(ind);
            return;
        }
        case IrTypeKind::Map: {
            const IrTypeMap& t = irCast<IrTypeMap>(v);
            d.open("IrType.Map");
            d.field("key", ind), dumpValue(d, t.key, ind + 2);
            d.field("value", ind), dumpValue(d, t.value, ind + 2);
            d.close(ind);
            return;
        }
        case IrTypeKind::Set: {
            d.open("IrType.Set");
            d.field("element", ind), dumpValue(d, irCast<IrTypeSet>(v).element, ind + 2);
            d.close(ind);
            return;
        }
        case IrTypeKind::Function: {
            const IrTypeFunction& t = irCast<IrTypeFunction>(v);
            d.open("IrType.Function");
            d.field("params", ind), dumpValue(d, t.params, ind + 2);
            d.field("ret", ind), dumpValue(d, t.ret, ind + 2);
            d.field("variadic", ind), dumpValue(d, t.variadic, ind + 2);
            d.field("receivers", ind), dumpValue(d, t.receivers, ind + 2);
            d.field("kind", ind), dumpValue(d, t.kind, ind + 2);
            d.field("isEscaping", ind), dumpValue(d, t.isEscaping, ind + 2);
            d.field("isInline", ind), dumpValue(d, t.isInline, ind + 2);
            d.field("isForeign", ind), dumpValue(d, t.isForeign, ind + 2);
            if (!t.exclusive.empty()) d.field("exclusive", ind), dumpValue(d, t.exclusive, ind + 2);
            d.close(ind);
            return;
        }
        case IrTypeKind::Task: {
            d.open("IrType.Task");
            d.field("result", ind), dumpValue(d, irCast<IrTypeTask>(v).result, ind + 2);
            d.close(ind);
            return;
        }
        case IrTypeKind::Tuple: {
            d.open("IrType.Tuple");
            d.field("elements", ind), dumpValue(d, irCast<IrTypeTuple>(v).elements, ind + 2);
            d.close(ind);
            return;
        }
        case IrTypeKind::Variant: {
            d.open("IrType.Variant");
            d.field("elements", ind), dumpValue(d, irCast<IrTypeVariant>(v).elements, ind + 2);
            d.close(ind);
            return;
        }
        case IrTypeKind::Nullable: {
            d.open("IrType.Nullable");
            d.field("inner", ind), dumpValue(d, irCast<IrTypeNullable>(v).inner, ind + 2);
            d.close(ind);
            return;
        }
        case IrTypeKind::Pointer: {
            const IrTypePointer& t = irCast<IrTypePointer>(v);
            d.open("IrType.Pointer");
            d.field("inner", ind), dumpValue(d, t.inner, ind + 2);
            d.field("mutable", ind), dumpValue(d, t.mutable_, ind + 2);
            d.close(ind);
            return;
        }
        case IrTypeKind::Named: {
            const IrTypeNamed& t = irCast<IrTypeNamed>(v);
            d.open("IrType.Named");
            d.field("name", ind), dumpValue(d, t.name, ind + 2);
            d.field("args", ind), dumpValue(d, t.args, ind + 2);
            d.field("constArgs", ind), dumpValue(d, t.constArgs, ind + 2);
            d.close(ind);
            return;
        }
    }
}

void dumpValue(Dumper& d, const FunctionSymbol& v, int ind) {
    d.open("FunctionSymbol");
    d.field("name", ind), dumpValue(d, v.name, ind + 2);
    d.field("params", ind), dumpValue(d, v.params, ind + 2);
    d.field("returnType", ind), dumpValue(d, v.returnType, ind + 2);
    d.field("isInline", ind), dumpValue(d, v.isInline, ind + 2);
    d.field("typeParams", ind), dumpValue(d, v.typeParams, ind + 2);
    d.field("paramNames", ind), dumpValue(d, v.paramNames, ind + 2);
    d.field("defaults", ind), dumpValue(d, v.defaults, ind + 2);
    d.field("isVariadic", ind), dumpValue(d, v.isVariadic, ind + 2);
    d.field("isTask", ind), dumpValue(d, v.isTask, ind + 2);
    d.field("isUnsafe", ind), dumpValue(d, v.isUnsafe, ind + 2);
    d.field("visibility", ind), dumpValue(d, v.visibility, ind + 2);
    d.field("memberCallStyle", ind), dumpValue(d, v.memberCallStyle, ind + 2);
    d.field("isBodyless", ind), dumpValue(d, v.isBodyless, ind + 2);
    d.field("returnTypeRef", ind), dumpValue(d, v.returnTypeRef, ind + 2);
    d.field("paramTypeRefs", ind), dumpValue(d, v.paramTypeRefs, ind + 2);
    d.field("whereClause", ind), dumpValue(d, v.whereClause, ind + 2);
    d.field("isReactive", ind), dumpValue(d, v.isReactive, ind + 2);
    d.field("exclusiveParams", ind), dumpValue(d, v.exclusiveParams, ind + 2);
    d.field("sharedParams", ind), dumpValue(d, v.sharedParams, ind + 2);
    d.field("returnedParams", ind), dumpValue(d, v.returnedParams, ind + 2);
    d.field("contextualParams", ind), dumpValue(d, v.contextualParams, ind + 2);
    d.field("isBridge", ind), dumpValue(d, v.isBridge, ind + 2);
    d.field("isForeign", ind), dumpValue(d, v.isForeign, ind + 2);
    d.close(ind);
}

void dumpValue(Dumper& d, const VariableSymbol& v, int ind) {
    d.open("VariableSymbol");
    d.field("name", ind), dumpValue(d, v.name, ind + 2);
    d.field("type", ind), dumpValue(d, v.type, ind + 2);
    d.field("mutable", ind), dumpValue(d, v.mutable_, ind + 2);
    d.field("visibility", ind), dumpValue(d, v.visibility, ind + 2);
    d.field("valueMutable", ind), dumpValue(d, v.valueMutable, ind + 2);
    d.field("hasStorageEffects", ind), dumpValue(d, v.hasStorageEffects, ind + 2);
    d.field("loopVariable", ind), dumpValue(d, v.loopVariable, ind + 2);
    d.field("sharedBorrow", ind), dumpValue(d, v.sharedBorrow, ind + 2);
    d.field("receiver", ind), dumpValue(d, v.receiver, ind + 2);
    d.field("nonNullGeneric", ind), dumpValue(d, v.nonNullGeneric, ind + 2);
    d.field("declaredRef", ind), dumpValue(d, v.declaredRef, ind + 2);
    d.close(ind);
}

void dumpValue(Dumper& d, const StructField& v, int ind) {
    d.open("StructField");
    d.field("name", ind), dumpValue(d, v.name, ind + 2);
    d.field("type", ind), dumpValue(d, v.type, ind + 2);
    d.field("mutable", ind), dumpValue(d, v.mutable_, ind + 2);
    d.field("visibility", ind), dumpValue(d, v.visibility, ind + 2);
    d.field("default", ind), dumpValue(d, v.default_, ind + 2);
    d.field("typeParamIndex", ind), dumpValue(d, v.typeParamIndex, ind + 2);
    d.field("isUnsafe", ind), dumpValue(d, v.isUnsafe, ind + 2);
    d.field("typeRef", ind), dumpValue(d, v.typeRef, ind + 2);
    d.close(ind);
}

void dumpValue(Dumper& d, const StructType& v, int ind) {
    d.open("StructType");
    d.field("name", ind), dumpValue(d, v.name, ind + 2);
    d.field("fields", ind), dumpValue(d, v.fields, ind + 2);
    d.field("typeParams", ind), dumpValue(d, v.typeParams, ind + 2);
    d.field("visibility", ind), dumpValue(d, v.visibility, ind + 2);
    d.field("isBridge", ind), dumpValue(d, v.isBridge, ind + 2);
    d.field("isUnion", ind), dumpValue(d, v.isUnion, ind + 2);
    d.field("literalKind", ind), dumpValue(d, v.literalKind, ind + 2);
    d.close(ind);
}

void dumpValue(Dumper& d, const SpecMethodSig& v, int ind) {
    d.open("SpecMethodSig");
    d.field("paramTypes", ind), dumpValue(d, v.paramTypes, ind + 2);
    d.field("returnType", ind), dumpValue(d, v.returnType, ind + 2);
    d.field("isProperty", ind), dumpValue(d, v.isProperty, ind + 2);
    d.field("paramTypeRefs", ind), dumpValue(d, v.paramTypeRefs, ind + 2);
    d.field("returnTypeRef", ind), dumpValue(d, v.returnTypeRef, ind + 2);
    d.field("owner", ind), dumpValue(d, v.owner, ind + 2);
    d.field("receiver", ind), dumpValue(d, v.receiver, ind + 2);
    d.field("typeParams", ind), dumpValue(d, v.typeParams, ind + 2);
    d.field("whereClause", ind), dumpValue(d, v.whereClause, ind + 2);
    d.close(ind);
}

void dumpValue(Dumper& d, const SpecSymbol& v, int ind) {
    d.open("SpecSymbol");
    d.field("methodNames", ind), dumpValue(d, v.methodNames, ind + 2);
    d.field("callback", ind), dumpValue(d, v.callback, ind + 2);
    d.field("isDecorator", ind), dumpValue(d, v.isDecorator, ind + 2);
    d.field("typeParams", ind), dumpValue(d, v.typeParams, ind + 2);
    d.field("decoratorTargets", ind), dumpValue(d, v.decoratorTargets, ind + 2);
    d.field("decoratorBindings", ind), dumpValue(d, v.decoratorBindings, ind + 2);
    d.field("propTypes", ind), dumpValue(d, v.propTypes, ind + 2);
    d.field("methodSigs", ind), dumpValue(d, v.methodSigs, ind + 2);
    d.field("parentNames", ind), dumpValue(d, v.parentNames, ind + 2);
    d.field("parents", ind), dumpValue(d, v.parents, ind + 2);
    d.field("requiredSpecs", ind), dumpValue(d, v.requiredSpecs, ind + 2);
    d.field("isBridge", ind), dumpValue(d, v.isBridge, ind + 2);
    d.field("typeDefaults", ind), dumpValue(d, v.typeDefaults, ind + 2);
    d.close(ind);
}

void dumpValue(Dumper& d, const TraitConformance& v, int ind) {
    d.open("TraitConformance");
    d.field("typeName", ind), dumpValue(d, v.typeName, ind + 2);
    d.field("contractName", ind), dumpValue(d, v.contractName, ind + 2);
    d.field("typeArgs", ind), dumpValue(d, v.typeArgs, ind + 2);
    d.field("isDecorator", ind), dumpValue(d, v.isDecorator, ind + 2);
    d.field("implTypeParams", ind), dumpValue(d, v.implTypeParams, ind + 2);
    if (v.condition) d.field("condition", ind), dumpValue(d, v.condition, ind + 2);
    d.close(ind);
}

void dumpValue(Dumper& d, const EnumValues& v, int ind) {
    d.open("SymbolTable.EnumValues");
    d.field("type", ind), dumpValue(d, v.type, ind + 2);
    d.field("cases", ind), dumpValue(d, v.cases, ind + 2);
    d.close(ind);
}

void dumpTable(Dumper& d, const SymbolTable& table, int ind) {
    d.open("TableDump");
    d.field("functions", ind), dumpValue(d, table.functions, ind + 2);
    d.field("scopes", ind), dumpValue(d, table.scopes, ind + 2);
    d.field("structs", ind), dumpValue(d, table.structs, ind + 2);
    d.field("enums", ind), dumpValue(d, table.enums, ind + 2);
    d.field("methods", ind), dumpValue(d, table.methods, ind + 2);
    d.field("specs", ind), dumpValue(d, table.specs, ind + 2);
    d.field("conformances", ind), dumpValue(d, table.conformances, ind + 2);
    d.field("slots", ind), dumpValue(d, table.slots, ind + 2);
    d.field("aliasMap", ind), dumpValue(d, table.aliasMap, ind + 2);
    d.field("enumValues", ind), dumpValue(d, table.enumValues, ind + 2);
    d.field("fails", ind), dumpValue(d, table.fails, ind + 2);
    d.field("universalInfix", ind), dumpValue(d, table.universalInfix, ind + 2);
    d.field("aliases", ind), dumpValue(d, table.aliases, ind + 2);
    d.close(ind);
}

}  // namespace azora
