// IrGenerator: valued-enum helpers, structural (tuple, array and variant enum)
// `==`/`hash`, witness descriptors and their dispatch functions (see Witnesses).
#include "ir/ir_generator.h"

#include <algorithm>

#include "base/failure.h"
#include "base/numbers.h"
#include "base/text.h"
#include "frontend/ast_util.h"
#include "ir/mangling.h"
#include "semantic/constraints.h"
#include "semantic/member_types.h"
#include "semantic/variadic_monomorphizer.h"
#include "semantic/program_passes.h"

namespace azora {

namespace {

VariableSymbol variable(const std::string& name, const IrType& type, bool mutable_) {
    VariableSymbol v;
    v.name = name;
    v.type = type;
    v.mutable_ = mutable_;
    return v;
}

const char* kindText(IrGenerator::StructuralKind kind) {
    switch (kind) {
        case IrGenerator::StructuralKind::EQUAL: return "equal";
        case IrGenerator::StructuralKind::HASH: return "hash";
        case IrGenerator::StructuralKind::FIND: return "find";
    }
    return "";
}

}  // namespace

/** `key.value`. A case named in place is its value, written out; any other reads it through the enum's helper. */
IrExpr IrGenerator::enumCaseValue(const IrExpr& target, const EnumValues& values) {
    if (const IrExprEnumLiteral* e = as<IrExprEnumLiteral>(target)) {
        for (const auto& [name, written] : values.cases) {
            if (name == e->variant) return enumValueIr(written, values.type);
        }
    }
    const std::string& enumName = irCast<IrTypeNamed>(typeOf(target)).name;
    std::string key = "value:" + enumName;
    if (!enumValueHelpers.contains(key)) {
        enumValueHelpers.set(key, EnumValueHelper{"__enum_value_" + std::to_string(enumValueHelpers.size()), enumName, false});
    }
    return call(enumValueHelpers.get(key)->name, {target}, values.type);
}

/** `raw as? Key` - the case whose value is [raw], or null. */
IrExpr IrGenerator::enumCaseOf(const IrExpr& raw, const IrTypeNamed& enumType) {
    std::string key = "case:" + enumType.name;
    if (!enumValueHelpers.contains(key)) {
        enumValueHelpers.set(key, EnumValueHelper{"__enum_case_" + std::to_string(enumValueHelpers.size()), enumType.name, true});
    }
    return call(enumValueHelpers.get(key)->name, {raw}, make(arena, IrTypeNullable{IrType(const_cast<IrTypeNamed*>(&enumType))}));
}

/** A case's [written] value built at the enum's value [type]; a tuple takes one written value per element. */
IrExpr IrGenerator::enumValueIr(const std::vector<Expr>& written, const IrType& type) {
    auto at = [&](const Expr& expr, const IrType& slot) -> IrExpr {
        IrExpr literal = literalAtDeclaredType(expr, slot);
        return literal ? literal : coerceToFloat(lowerExpr(expr), slot);
    };
    if (const IrTypeTuple* t = irAs<IrTypeTuple>(type)) {
        std::vector<IrExpr> elements;
        for (size_t i = 0; i < written.size() && i < t->elements.size(); i++) elements.push_back(at(written[i], t->elements[i]));
        return make(arena, IrExprTupleLit{std::move(elements), type});
    }
    if (written.empty()) failWith(FailureKind::NoSuchElement, "List is empty.");
    if (written.size() > 1) failArgument("List has more than one element.");
    return at(written[0], type);
}

/** The helpers enumCaseValue and enumCaseOf asked for: a test per case. */
std::vector<IrTopLevel> IrGenerator::enumValueFunctions() {
    std::vector<EnumValueHelper> helpers;
    for (const auto& [key, helper] : enumValueHelpers) helpers.push_back(helper);
    std::vector<IrTopLevel> out;
    for (const EnumValueHelper& helper : helpers) {
        const EnumValues* values = table.lookupEnumValues(helper.enumName);
        if (!values) fail("'" + helper.enumName + "' carries no values");
        IrType enumType = named(helper.enumName);
        table.pushScope();
        pushNameScope();
        struct Restore {
            IrGenerator& self;
            ~Restore() {
                self.popNameScope();
                self.table.popScope();
            }
        } restore{*this};
        if (!helper.toCase) {
            std::string caseName = registerName("__case");
            table.defineVariable(variable("__case", enumType, false));
            std::vector<IrStmt> tests;
            for (size_t i = 0; i + 1 < values->cases.size(); i++) {
                const auto& [name, written] = values->cases[i];
                ExprMember enumMember;
                enumMember.target = make(arena, ExprIdentifier{helper.enumName, 0});
                enumMember.name = name;
                IrExpr same = lowerExpr(make(arena, ExprBinary{make(arena, ExprIdentifier{"__case", 0}), TokenType::EQUAL_EQUAL,
                                                               make(arena, std::move(enumMember)), 0}));
                tests.push_back(make(arena, IrStmtIf{same, {make(arena, IrStmtReturn{enumValueIr(written, values->type)})}, std::nullopt}));
            }
            // The last case is what is left: the enum has no other.
            if (!values->cases.empty()) tests.push_back(make(arena, IrStmtReturn{enumValueIr(values->cases.back().second, values->type)}));
            out.push_back(make(arena, IrTopLevelFunc{IrFunction{helper.name, {{caseName, enumType}}, values->type, std::move(tests)}}));
        } else {
            std::string raw = registerName("__raw");
            table.defineVariable(variable("__raw", values->type, false));
            IrExpr rawValue = var(raw, values->type);
            std::vector<IrStmt> tests;
            for (const auto& [name, written] : values->cases) {
                IrExpr value = enumValueIr(written, values->type);
                IrExpr same = irIs<IrTypeTuple>(values->type) ? structuralCall(StructuralKind::EQUAL, values->type, {rawValue, value}, IrTypes::boolean())
                                                               : make(arena, IrExprBinary{rawValue, IrBinaryOp::EQ, value, IrTypes::boolean()});
                tests.push_back(make(arena, IrStmtIf{same, {make(arena, IrStmtReturn{irEnumLiteral(arena, helper.enumName, name)})}, std::nullopt}));
            }
            tests.push_back(make(arena, IrStmtReturn{lowerExpr(make(arena, ExprNullLiteral{}))}));
            out.push_back(make(arena, IrTopLevelFunc{IrFunction{helper.name, {{raw, values->type}}, make(arena, IrTypeNullable{enumType}), std::move(tests)}}));
        }
    }
    return out;
}

bool IrGenerator::isStructural(const IrType& type) { return irIs<IrTypeTuple>(type) || irIs<IrTypeArray>(type); }

/** A call to the helper that applies [kind] to a value of [type] part by part, registering it to be emitted. */
IrExpr IrGenerator::structuralCall(StructuralKind kind, const IrType& type, const std::vector<IrExpr>& args, const IrType& result) {
    std::string key = std::string(kindText(kind)) + ":" + typeKey(type);
    if (!structuralHelpers.contains(key)) {
        structuralHelpers.set(key, StructuralHelper{std::string("__structural_") + kindText(kind) + "_" + std::to_string(structuralHelpers.size()), kind, type});
    }
    return call(structuralHelpers.get(key)->name, args, result);
}

/** A call to dispatch function [name], which is then emitted. */
IrExpr IrGenerator::witnessCall(const std::string& name, const std::vector<IrExpr>& args, const IrType& type) {
    witnessDispatchers.add(name);
    return call(name, args, type);
}

void IrGenerator::initWitnesses(const Program& program) {
    packWitnessBounds.clear();
    packTypeParams.clear();
    packFieldRefs.clear();
    variantDecls.clear();
    dropSources = {};
    functionWitnessBounds.clear();
    witnessTypes.clear();
    witnessNeeds.clear();
    witnessDispatchers.clear();
    requiredMembers.clear();
    memberWitnesses.clear();
    dispatchSpecs.clear();
    packRequirements.clear();
    specMemberWitnesses.clear();
    structuralHelpers.clear();
    structuralBuilt = 0;
    for (size_t id = 0; id < interfaceWitnesses.size(); id++) {
        const auto& [type, needs] = interfaceWitnesses[id];
        witnessTypes.set(typeKey(type), type);
        if (needs.empty()) continue;
        witnessNeeds[(int32_t)id] = needs;
        // The packages were compiled without an `==` that only the program declares for a type of theirs.
        if (needs.contains(Witnesses::DROP) && comparedByValue(type)) witnessNeeds[(int32_t)id].add(Witnesses::SAME);
    }
    for (const std::string& d : interfaceWitnessDispatchers) witnessDispatchers.add(d);
    witnessBounds = {};
    witnessSources = {};
    scopeTypeParams = {};
    declaredRefs = {};
    expectedRef = TypeRef{};
    builtRef = TypeRef{};
    currentReturnRef = TypeRef{};
    // A type can reach a bounded member through more than one erased call.
    // Retain its identity at the first call, including for trivial scalars.
    auto recordDispatch = [&](const std::vector<std::string>& params, const Expr& clause) {
        if (!clause) return;
        auto builtin = Witnesses::bounds(clause, params);
        for (const auto& [param, bounds] : Bounds::declared(params, clause)) {
            const auto* needs = builtin.get(param);
            for (const auto& bound : bounds.items) {
                if (needs && (needs->contains(bound.spec) || bound.spec == Witnesses::COPY)) continue;
                if (table.lookupSpec(bound.spec)) dispatchSpecs.add(bound.spec);
            }
        }
    };
    for (const TopLevel& item : program.items) {
        if (const auto* f = as<TopLevelFunc>(item)) recordDispatch(f->decl.typeParams, f->decl.whereClause);
        if (const auto* impl = as<TopLevelImpl>(item)) {
            recordDispatch(impl->typeParams, impl->whereClause);
            for (const auto& method : impl->methods) {
                recordDispatch(impl->typeParams, method.whereClause);
                recordDispatch(method.typeParams, method.whereClause);
            }
        }
        if (const TopLevelSlot* variant = as<TopLevelSlot>(item)) variantDecls[variant->name] = variant;
        const TopLevelPack* pack = as<TopLevelPack>(item);
        if (!pack || pack->isBridge) continue;
        packTypeParams[pack->name] = pack->typeParams;
        if (pack->whereClause) {
            packRequirements[pack->name] = pack->whereClause;
            recordDispatch(pack->typeParams, pack->whereClause);
        }
        OrderedMap<std::string, TypeRef> fields;
        for (const PackField& f : pack->fields) fields.set(f.name, f.type);
        packFieldRefs[pack->name] = fields;
        OrderedMap<std::string, OrderedSet<std::string>> bounds = Witnesses::bounds(*pack);
        if (!bounds.empty()) packWitnessBounds[pack->name] = bounds;
    }
    initPackDrops(program);
    // What every pack asks of its parameters, with the `Number` its values store no descriptor of.
    std::unordered_map<std::string, OrderedMap<std::string, OrderedSet<std::string>>> asked;
    for (const TopLevel& item : program.items) {
        const TopLevelPack* pack = as<TopLevelPack>(item);
        if (pack && pack->whereClause) asked[pack->name] = Witnesses::bounds(pack->whereClause, pack->typeParams);
    }
    for (const TopLevel& item : program.items) {
        const TopLevelFunc* func = as<TopLevelFunc>(item);
        if (!func) continue;
        const FuncDecl& decl = func->decl;
        // A heterogeneous pack has one descriptor per element, not a single one for the whole pack.
        OrderedMap<std::string, OrderedSet<std::string>> own;
        for (const auto& [param, specs] : Witnesses::bounds(decl.whereClause, decl.typeParams)) {
            if (!decl.variadicParam || param != *decl.variadicParam) own.set(param, specs);
        }
        // A pack's type-scoped members take its parameters as their own, and its bounds with them.
        OrderedMap<std::string, OrderedSet<std::string>> owner;
        size_t at = decl.name.rfind("__");
        std::string ownerName = at == std::string::npos ? "" : decl.name.substr(0, at);
        if (auto it = asked.find(ownerName); it != asked.end()) {
            for (const auto& [param, specs] : it->second) {
                bool typeParam = false;
                for (const std::string& tp : decl.typeParams) typeParam = typeParam || tp == param;
                if (typeParam) owner.set(param, specs);
            }
        }
        OrderedMap<std::string, OrderedSet<std::string>> merged;
        for (const std::string& param : decl.typeParams) {
            OrderedSet<std::string> specs;
            if (const OrderedSet<std::string>* o = own.get(param)) specs = *o;
            if (const OrderedSet<std::string>* p = owner.get(param)) {
                for (const std::string& s : *p) specs.add(s);
            }
            if (!specs.empty()) merged.set(param, specs);
        }
        if (!merged.empty()) functionWitnessBounds[decl.name] = merged;
    }
    initMemberWitnesses(program);
    initDropParams(program);
}

/** The descriptors members take for bounds on their type's parameters, which the pack's own fields do not carry. */
void IrGenerator::initMemberWitnesses(const Program& program) {
    for (const TopLevel& item : program.items) {
        const TopLevelSpec* spec = as<TopLevelSpec>(item);
        if (!spec) continue;
        for (const FuncDecl& member : spec->methods) {
            std::vector<std::string> params;
            for (const std::string& p : spec->typeParams) {
                bool own = false;
                for (const std::string& mp : member.typeParams) own = own || mp == p;
                if (!own) params.push_back(p);
            }
            OrderedMap<std::string, OrderedSet<std::string>> bounds = Witnesses::bounds(member.whereClause, params);
            std::vector<std::pair<std::string, OrderedSet<std::string>>> list;
            for (const std::string& param : spec->typeParams) {
                if (const OrderedSet<std::string>* b = bounds.get(param)) list.emplace_back(param, *b);
            }
            if (!list.empty()) specMemberWitnesses[{spec->name, member.name}] = list;
        }
    }
    for (const TopLevel& item : program.items) {
        const TopLevelImpl* impl = as<TopLevelImpl>(item);
        if (!impl) continue;
        auto pp = packTypeParams.find(impl->typeName);
        if (pp == packTypeParams.end()) continue;
        const std::vector<std::string>& packParams = pp->second;
        const std::vector<std::string>& implParams = impl->typeParams.empty() ? packParams : impl->typeParams;
        auto packParamOf = [&](const std::optional<std::string>& name) -> std::optional<std::string> {
            if (!name) return std::nullopt;
            for (size_t i = 0; i < implParams.size(); i++) {
                if (implParams[i] == *name) return i < packParams.size() ? std::optional<std::string>(packParams[i]) : std::nullopt;
            }
            return std::nullopt;
        };
        OrderedMap<std::string, OrderedSet<std::string>> fields;
        if (auto pb = packWitnessBounds.find(impl->typeName); pb != packWitnessBounds.end()) fields = pb->second;
        std::vector<std::string> specParams;
        if (impl->traitName) {
            if (const SpecSymbol* s = table.lookupSpec(*impl->traitName)) specParams = s->typeParams;
        }
        // The spec caller cannot pass implementation-only witnesses. A stored
        // parameter already has a signed descriptor on the receiver.
        bool viewed = impl->traitName && table.conditionalViews.contains(impl->typeName + "." + *impl->traitName);
        auto stored = [&](const std::string& param) {
            auto it = packDropParams.find(impl->typeName);
            return it != packDropParams.end() && std::find(it->second.begin(), it->second.end(), param) != it->second.end();
        };
        for (const FuncDecl& member : impl->methods) {
            std::vector<std::string> params;
            for (const std::string& p : implParams) {
                bool own = false;
                for (const std::string& mp : member.typeParams) own = own || mp == p;
                if (!own) params.push_back(p);
            }
            OrderedMap<std::string, OrderedSet<std::string>> own = Witnesses::bounds(member.whereClause, params);
            std::vector<MemberWitness> list;
            auto throughSpec = impl->traitName ? specMemberWitnesses.find({*impl->traitName, member.name}) : specMemberWitnesses.end();
            if (throughSpec != specMemberWitnesses.end()) {
                for (const auto& [specParam, needs] : throughSpec->second) {
                    std::optional<std::string> implParam;
                    int64_t index = -1;
                    for (size_t i = 0; i < specParams.size(); i++) {
                        if (specParams[i] == specParam) {
                            index = (int64_t)i;
                            break;
                        }
                    }
                    if (index >= 0 && (size_t)index < impl->traitArgs.size()) {
                        if (const TypeRefNamed* n = as<TypeRefNamed>(impl->traitArgs[(size_t)index]); n && n->args.empty()) {
                            for (const std::string& ip : implParams) {
                                if (ip == n->name) implParam = n->name;
                            }
                        }
                    }
                    OrderedSet<std::string> all = needs;
                    if (implParam) {
                        if (const OrderedSet<std::string>* more = own.get(*implParam)) {
                            for (const std::string& s : *more) all.add(s);
                        }
                    }
                    list.push_back(MemberWitness{packParamOf(implParam), all, true});
                }
            } else {
                for (const std::string& implParam : implParams) {
                    const OrderedSet<std::string>* needs = own.get(implParam);
                    if (!needs) continue;
                    std::optional<std::string> param = packParamOf(implParam);
                    if (!param) continue;
                    bool onReceiver = viewed && stored(*param);
                    if (onReceiver) {
                        for (const auto& need : *needs) dispatchSpecs.add(need);
                    }
                    list.push_back(MemberWitness{param, *needs, !onReceiver && !fields.contains(*param)});
                }
            }
            if (!list.empty()) memberWitnesses[{impl->typeName, witnessMemberKey(impl->typeName, member)}] = list;
        }
    }
}

/**
 * The name [member] of [typeName] keys its member witnesses by: its own name, or
 * for a ctor the factory a construction calls - overloads differ in what they bound.
 */
std::string IrGenerator::witnessMemberKey(const std::string& typeName, const FuncDecl& member) {
    if (member.name != "ctor" || member.params.empty()) return member.name;
    int32_t arity = (int32_t)member.params.size() - std::min<int32_t>(member.contextualParams, (int32_t)member.params.size());
    return ctorFactorySymbol(typeName, arity, member.isRepeated);
}

/** The descriptors a call to [member] of [receiver] passes for the member's bounds on the type's parameters. */
std::vector<IrExpr> IrGenerator::memberDescriptorArgs(const IrTypeNamed& receiver, const std::string& member, const Expr& target, int32_t line) {
    if (!memberWitnesses.count({receiver.name, member})) return {};
    return memberDescriptorArgs(receiver, member, as<TypeRefNamed>(stripRef(declaredRefOf(target))), line);
}

/** As above, with the receiver's type as written (`Bag<T>` in `Bag<T>(…)`) when there is one. */
std::vector<IrExpr> IrGenerator::memberDescriptorArgs(const IrTypeNamed& receiver, const std::string& member, const TypeRefNamed* declared, int32_t line) {
    auto entries = memberWitnesses.find({receiver.name, member});
    if (entries == memberWitnesses.end()) return {};
    std::vector<std::string> packParams;
    if (auto pp = packTypeParams.find(receiver.name); pp != packTypeParams.end()) packParams = pp->second;
    if (declared && declared->args.size() != packParams.size()) declared = nullptr;
    std::vector<IrExpr> out;
    for (const MemberWitness& witness : entries->second) {
        IrExpr descriptor;
        if (!witness.param) {
            descriptor = make(arena, IrExprIntLiteral{-1, IrTypes::intType()});
        } else {
            int64_t index = -1;
            for (size_t i = 0; i < packParams.size(); i++) {
                if (packParams[i] == *witness.param) {
                    index = (int64_t)i;
                    break;
                }
            }
            std::string what = "'" + *witness.param + "' of '" + receiver.name + "." + member + "'";
            if (declared && index >= 0 && (size_t)index < declared->args.size()) {
                descriptor = descriptorOf(declared->args[(size_t)index], witness.needs, what, line);
            } else {
                IrType arg = index >= 0 && (size_t)index < receiver.args.size() ? receiver.args[(size_t)index] : IrTypes::any();
                descriptor = descriptorOf(arg, witness.needs, what, line);
            }
        }
        if (witness.passed) out.push_back(descriptor);
    }
    return out;
}

/** The copy of the operator [mangled] made for the types of [receiver], or the one it is where the checker asked for none. */
std::string IrGenerator::typedOperator(const IrTypeNamed& receiver, const std::string& mangled) {
    if (receiver.args.empty() || !table.copiedFunctions.contains(mangled)) return mangled;
    std::vector<TypeRef> arguments;
    for (size_t i = 0; i < receiver.args.size(); i++) {
        bool number = i < receiver.constArgs.size() && receiver.constArgs[i];
        arguments.push_back(number ? TypeRef(make(arena, TypeRefConst{*receiver.constArgs[i], std::nullopt})) : typeRefOf(arena, receiver.args[i]));
    }
    const OrderedMap<std::string, std::string>* members = table.methods.get(receiver.name);
    if (!members) return mangled;
    for (const auto& [member, symbol] : *members) {
        if (symbol == mangled) return table.lookupMethod(receiver.name, MonoNames::mangle(member, arguments)).value_or(mangled);
    }
    return mangled;
}

/**
 * The descriptors a declared operator [mangled] of [receiver] takes for its
 * bounds on the type's parameters: an operator is one of the type's members,
 * reached by its operator rather than by name.
 */
std::vector<IrExpr> IrGenerator::operatorDescriptorArgs(const IrTypeNamed& receiver, const std::string& mangled, const Expr& target, int32_t line) {
    const OrderedMap<std::string, std::string>* members = table.methods.get(receiver.name);
    if (!members) return {};
    for (const auto& [member, symbol] : *members) {
        if (symbol == mangled && memberWitnesses.count({receiver.name, member})) return memberDescriptorArgs(receiver, member, target, line);
    }
    return {};
}

/** What a call through a spec-typed value passes for the member's bounds on the declaring spec's parameters. */
std::vector<IrExpr> IrGenerator::specDescriptorArgs(const IrTypeNamed& receiver, const std::string& owner, const std::string& member, const Expr& target,
                                                    int32_t line) {
    auto entries = specMemberWitnesses.find({owner, member});
    if (entries == specMemberWitnesses.end()) return {};
    std::vector<std::string> ownerParams;
    if (const SpecSymbol* s = table.lookupSpec(owner)) ownerParams = s->typeParams;
    std::optional<std::vector<TypeRef>> declared;
    if (const TypeRefNamed* n = as<TypeRefNamed>(stripRef(declaredRefOf(target)))) {
        OrderedSet<std::string> seen;
        declared = specArgsAs(*n, owner, seen);
    }
    std::unordered_set<std::string> seen;
    const IrTypeNamed* ancestor = asAncestorSpec(arena, table, receiver, owner, seen);
    std::vector<IrExpr> out;
    for (const auto& [param, needs] : entries->second) {
        int64_t index = -1;
        for (size_t i = 0; i < ownerParams.size(); i++) {
            if (ownerParams[i] == param) {
                index = (int64_t)i;
                break;
            }
        }
        std::string what = "'" + param + "' of '" + owner + "." + member + "'";
        if (declared && index >= 0 && (size_t)index < declared->size()) {
            out.push_back(descriptorOf((*declared)[(size_t)index], needs, what, line));
        } else {
            IrType arg = ancestor && index >= 0 && (size_t)index < ancestor->args.size() ? ancestor->args[(size_t)index] : IrTypes::any();
            out.push_back(descriptorOf(arg, needs, what, line));
        }
    }
    return out;
}

/** [ref]'s arguments seen as its ancestor spec [owner]'s, or none when it is not one. */
std::optional<std::vector<TypeRef>> IrGenerator::specArgsAs(const TypeRefNamed& ref, const std::string& owner, OrderedSet<std::string>& seen) {
    if (ref.name == owner) return ref.args;
    if (!seen.add(ref.name)) return std::nullopt;
    const SpecSymbol* spec = table.lookupSpec(ref.name);
    if (!spec) return std::nullopt;
    if (ref.args.size() != spec->typeParams.size()) return std::nullopt;
    OrderedMap<std::string, TypeRef> bindings;
    for (size_t i = 0; i < spec->typeParams.size(); i++) bindings.set(spec->typeParams[i], ref.args[i]);
    for (const TypeRef& parent : spec->parents) {
        TypeRef passed = substituteMemberType(arena, parent, bindings);
        const TypeRefNamed* n = as<TypeRefNamed>(passed);
        if (!n) continue;
        if (std::optional<std::vector<TypeRef>> args = specArgsAs(*n, owner, seen)) return args;
    }
    return std::nullopt;
}

/** Records what a local was declared as, or what its initializer says it holds. */
void IrGenerator::declareRef(const std::string& name, const TypeAnnotation& type, const Expr& initializer) {
    declareAs(name, type.ref ? type.ref : declaredRefOf(initializer));
}

/** Records that local [name] is declared [ref], or that nothing says what it is. Returns what was recorded before. */
TypeRef IrGenerator::declareAs(const std::string& name, const TypeRef& ref) {
    const TypeRef* before = declaredRefs.get(name);
    TypeRef saved = before ? *before : TypeRef{};
    if (ref) declaredRefs.set(name, ref);
    else declaredRefs.remove(name);
    return saved;
}

TypeRef IrGenerator::stripRef(const TypeRef& ref) {
    if (const TypeRefReference* r = as<TypeRefReference>(ref)) return stripRef(r->inner);
    return ref;
}

/** What a pointer, array or `Array<T>` holds. */
TypeRef IrGenerator::elementRefOf(const TypeRef& ref) {
    TypeRef r = stripRef(ref);
    if (const TypeRefPointer* p = as<TypeRefPointer>(r)) return p->inner;
    if (const TypeRefArray* a = as<TypeRefArray>(r)) return a->element;
    if (const TypeRefNamed* n = as<TypeRefNamed>(r)) {
        if (!n->args.empty() && n->name == Intrinsics::ARRAY) return n->args[0];
    }
    return TypeRef{};
}

/** What part [part] of a tuple declared [ref] was declared as; `(A, B)`, `Tuple<A, B>` and an alias of either name the same type. */
TypeRef IrGenerator::tuplePartRef(const TypeRef& ref, int32_t part) {
    TypeRef whole = stripRef(ref);
    if (const TypeRefFailable* failable = as<TypeRefFailable>(whole)) whole = failable->ok;
    if (const TypeRefNamed* alias = as<TypeRefNamed>(whole); alias && alias->name != "Tuple") {
        const TypeRef* target = IrTypes::aliases().get(alias->name);
        const TypeRefNamed* itself = target ? as<TypeRefNamed>(*target) : nullptr;
        return target && !(itself && itself->name == alias->name) ? tuplePartRef(*target, part) : TypeRef{};
    }
    const TypeRefTuple* tuple = as<TypeRefTuple>(whole);
    const TypeRefNamed* named = as<TypeRefNamed>(whole);
    const std::vector<TypeRef>* parts = tuple ? &tuple->elements : named && named->name == "Tuple" ? &named->args : nullptr;
    return parts && part >= 0 && (size_t)part < parts->size() ? (*parts)[(size_t)part] : TypeRef{};
}

/** The type [expr] was declared with, as far as declarations say. */
TypeRef IrGenerator::declaredRefOf(const Expr& expr) {
    switch (expr.kind()) {
        case ExprKind::Identifier: {
            const TypeRef* r = declaredRefs.get(cast<ExprIdentifier>(expr).name);
            return r ? *r : TypeRef{};
        }
        case ExprKind::Grouping: return declaredRefOf(cast<ExprGrouping>(expr).expr);
        // `take x`, `lend x`, `x.&`: the value is still `x`'s, of `x`'s type.
        case ExprKind::Isolated: return declaredRefOf(cast<ExprIsolated>(expr).value);
        case ExprKind::Member: {
            const ExprMember& m = cast<ExprMember>(expr);
            // `row.1` is written as a member.
            if (std::optional<int32_t> part = toIntOrNull(m.name, 10)) return tuplePartRef(declaredRefOf(m.target), *part);
            return fieldRefOf(m.target, m.name);
        }
        case ExprKind::TupleAccess: return tuplePartRef(declaredRefOf(cast<ExprTupleAccess>(expr).target), cast<ExprTupleAccess>(expr).index);
        // An array's element; through any other type, what its `oper[]` declares it answers.
        case ExprKind::Index: {
            const Expr& target = cast<ExprIndex>(expr).target;
            if (TypeRef element = elementRefOf(declaredRefOf(target))) return element;
            return memberRefOf(target, "oper[]");
        }
        // What a `U^` leads to is a `U`; through any other type, what its `oper.*` declares it answers.
        case ExprKind::Deref: {
            const Expr& target = cast<ExprDeref>(expr).target;
            const TypeRefPointer* pointer = as<TypeRefPointer>(stripRef(declaredRefOf(target)));
            return pointer ? pointer->inner : memberRefOf(target, "oper.*");
        }
        case ExprKind::Call: return returnedRefOf(cast<ExprCall>(expr));
        // `r.lower.offset(…)`: what a member declares it returns, read in its owner's arguments.
        case ExprKind::MethodCall: return memberRefOf(cast<ExprMethodCall>(expr).target, cast<ExprMethodCall>(expr).name);
        // `a * b + c`: arithmetic on a `Number` type parameter's values is another of its values.
        case ExprKind::Binary: {
            const ExprBinary& b = cast<ExprBinary>(expr);
            bool arithmetic = b.op == TokenType::PLUS || b.op == TokenType::MINUS || b.op == TokenType::STAR || b.op == TokenType::SLASH ||
                              b.op == TokenType::PERCENT;
            if (!arithmetic) return TypeRef{};
            for (const Expr& operand : {b.left, b.right}) {
                TypeRef held = declaredRefOf(operand);
                if (numberParamNamed(held)) return held;
            }
            return TypeRef{};
        }
        case ExprKind::Unary: {
            const ExprUnary& u = cast<ExprUnary>(expr);
            if (u.op != TokenType::MINUS) return TypeRef{};
            TypeRef held = declaredRefOf(u.operand);
            return numberParamNamed(held) ? held : TypeRef{};
        }
        // `if c then x else 1`: a branch's `Number` type parameter, when the other reads as one too.
        case ExprKind::IfExpr: {
            const ExprIfExpr& e = cast<ExprIfExpr>(expr);
            for (const Expr& branch : {e.thenExpr, e.elseExpr}) {
                TypeRef held = declaredRefOf(branch);
                if (numberParamNamed(held) && readsAsNumber(expr, cast<TypeRefNamed>(stripRef(held)).name)) return held;
            }
            return TypeRef{};
        }
        default: return TypeRef{};
    }
}

/** Whether [ref] names a type parameter in scope that is bounded by `Number` and has a descriptor. */
bool IrGenerator::numberParamNamed(const TypeRef& ref) {
    const TypeRefNamed* n = as<TypeRefNamed>(stripRef(ref));
    if (!n || !n->args.empty() || !witnessSources.contains(n->name)) return false;
    const OrderedSet<std::string>* bounds = witnessBounds.get(n->name);
    return bounds && bounds->contains(Witnesses::NUMBER);
}

/** The declared result of member [name] of [target]'s declared type, in that type's arguments. */
TypeRef IrGenerator::memberRefOf(const Expr& target, const std::string& name) {
    const TypeRefNamed* owner = as<TypeRefNamed>(stripRef(declaredRefOf(target)));
    if (!owner) return TypeRef{};
    std::optional<std::string> mangled = table.lookupMethod(owner->name, name);
    // Through a spec-typed value (`other: Set<T>`) the member is the spec's,
    // in the arguments the value's type gives the spec that declares it.
    if (!mangled && table.lookupSpec(owner->name)) {
        const SpecMethodSig* sig = table.lookupSpecMethod(owner->name, name);
        const SpecSymbol* declaring = sig ? table.lookupSpec(sig->owner.empty() ? owner->name : sig->owner) : nullptr;
        if (!sig || !sig->returnTypeRef || !declaring) return TypeRef{};
        OrderedSet<std::string> seen;
        std::optional<std::vector<TypeRef>> args = specArgsAs(*owner, sig->owner.empty() ? owner->name : sig->owner, seen);
        if (!args || args->size() != declaring->typeParams.size()) return sig->returnTypeRef;
        OrderedMap<std::string, TypeRef> by;
        for (size_t i = 0; i < declaring->typeParams.size(); i++) by.set(declaring->typeParams[i], (*args)[i]);
        return substituteTypeParams(sig->returnTypeRef, by);
    }
    if (!mangled) return TypeRef{};
    const FunctionSymbol* f = table.lookupFunction(*mangled);
    if (!f || !f->returnTypeRef) return TypeRef{};
    TypeRef returned = f->returnTypeRef;
    std::vector<std::string> params;
    if (auto pp = packTypeParams.find(owner->name); pp != packTypeParams.end()) params = pp->second;
    if (owner->args.size() != params.size()) return returned;
    OrderedMap<std::string, TypeRef> by;
    for (size_t i = 0; i < params.size(); i++) by.set(params[i], owner->args[i]);
    return substituteTypeParams(returned, by);
}

/**
 * What a call returns, in the type arguments it was written or inferred with:
 * the pack a construction builds, or a function's declared result. None where
 * a type argument is unknown.
 */
TypeRef IrGenerator::returnedRefOf(const ExprCall& callExpr) {
    const std::vector<TypeRef>& args = callExpr.typeArgs.empty() && callExpr.inferredTypeArgs ? *callExpr.inferredTypeArgs : callExpr.typeArgs;
    bool unknown = std::any_of(args.begin(), args.end(), [](const TypeRef& t) { return !t || isHole(t); });
    if (!callExpr.receiver && packTypeParams.count(callExpr.callee)) {
        if (unknown || args.size() != packTypeParams[callExpr.callee].size()) return TypeRef{};
        TypeRefNamed built;
        built.name = callExpr.callee;
        built.args = args;
        return make(arena, std::move(built));
    }
    if (callExpr.receiver) return TypeRef{};
    const FuncDecl* decl = nullptr;
    if (auto it = functionDecls.find(callExpr.callee); it != functionDecls.end()) decl = it->second;
    if (!decl) {
        if (const FunctionSymbol* f = table.lookupFunction(callExpr.callee)) {
            if (auto it = functionDecls.find(f->name); it != functionDecls.end()) decl = it->second;
        }
    }
    if (!decl || !decl->returnType.ref) return TypeRef{};
    if (decl->typeParams.empty()) return decl->returnType.ref;
    // Each type argument as the call's descriptors read it: written, else bound by
    // what the arguments were declared as (`mixed(x)` in generic code), else inferred.
    OrderedMap<std::string, TypeRef> by;
    for (const std::string& param : decl->typeParams) {
        TypeRef arg = calledTypeArg(decl, callExpr, decl->typeParams, param);
        if (!arg || isHole(arg)) return TypeRef{};
        by.set(param, arg);
    }
    return substituteTypeParams(decl->returnType.ref, by);
}

TypeRef IrGenerator::fieldRefOf(const Expr& target, const std::string& field) {
    const TypeRefNamed* owner = as<TypeRefNamed>(stripRef(declaredRefOf(target)));
    if (!owner) return TypeRef{};
    const TypeRef* ref = nullptr;
    if (auto it = packFieldRefs.find(owner->name); it != packFieldRefs.end()) ref = it->second.get(field);
    if (!ref) return memberRefOf(target, field);
    std::vector<std::string> params;
    if (auto pp = packTypeParams.find(owner->name); pp != packTypeParams.end()) params = pp->second;
    if (owner->args.size() != params.size()) return *ref;
    OrderedMap<std::string, TypeRef> by;
    for (size_t i = 0; i < params.size(); i++) by.set(params[i], owner->args[i]);
    return substituteTypeParams(*ref, by);
}

TypeRef IrGenerator::substituteTypeParams(const TypeRef& ref, const OrderedMap<std::string, TypeRef>& by) {
    switch (ref.kind()) {
        case TypeRefKind::Named: {
            const TypeRefNamed& n = cast<TypeRefNamed>(ref);
            if (n.args.empty()) {
                if (const TypeRef* bound = by.get(n.name)) return *bound;
            }
            TypeRefNamed c = n;
            for (TypeRef& a : c.args) a = substituteTypeParams(a, by);
            return make(arena, std::move(c));
        }
        case TypeRefKind::Pointer: {
            TypeRefPointer c = cast<TypeRefPointer>(ref);
            c.inner = substituteTypeParams(c.inner, by);
            return make(arena, std::move(c));
        }
        case TypeRefKind::Reference: {
            TypeRefReference c = cast<TypeRefReference>(ref);
            c.inner = substituteTypeParams(c.inner, by);
            return make(arena, std::move(c));
        }
        case TypeRefKind::Array: {
            TypeRefArray c = cast<TypeRefArray>(ref);
            c.element = substituteTypeParams(c.element, by);
            return make(arena, std::move(c));
        }
        case TypeRefKind::Tuple: {
            TypeRefTuple c = cast<TypeRefTuple>(ref);
            for (TypeRef& e : c.elements) e = substituteTypeParams(e, by);
            return make(arena, std::move(c));
        }
        case TypeRefKind::Nullable: {
            TypeRefNullable c = cast<TypeRefNullable>(ref);
            c.inner = substituteTypeParams(c.inner, by);
            return make(arena, std::move(c));
        }
        case TypeRefKind::Map: {
            TypeRefMap c = cast<TypeRefMap>(ref);
            c.key = substituteTypeParams(c.key, by);
            c.value = substituteTypeParams(c.value, by);
            return make(arena, std::move(c));
        }
        case TypeRefKind::Set: {
            TypeRefSet c = cast<TypeRefSet>(ref);
            c.element = substituteTypeParams(c.element, by);
            return make(arena, std::move(c));
        }
        case TypeRefKind::Function: {
            TypeRefFunction c = cast<TypeRefFunction>(ref);
            for (TypeRef& p : c.params) p = substituteTypeParams(p, by);
            for (TypeRef& r : c.receivers) r = substituteTypeParams(r, by);
            c.ret = substituteTypeParams(c.ret, by);
            return make(arena, std::move(c));
        }
        default:
            return ref;
    }
}

/** `Array<T>` written as a named type, in the form a variadic parameter has. */
TypeRef IrGenerator::arrayForm(const TypeRef& ref) {
    const TypeRefNamed* n = as<TypeRefNamed>(ref);
    if (n && n->name == Intrinsics::ARRAY && n->args.size() == 1) {
        TypeRefArray a;
        a.element = n->args[0];
        return make(arena, std::move(a));
    }
    return ref;
}

/** The bounded type parameter [expr] holds a value of, if it holds one. */
std::optional<std::string> IrGenerator::witnessParamOf(const Expr& expr) {
    const TypeRefNamed* ref = as<TypeRefNamed>(stripRef(declaredRefOf(expr)));
    if (!ref || !ref->args.empty()) return std::nullopt;
    if (witnessBounds.contains(ref->name) && !witnessSources.contains(ref->name)) {
        throw WitnessError{"line " + std::to_string(lineOf(expr)) + ": element-wise witness dispatch for heterogeneous pack '" + ref->name +
                           "' is not supported yet"};
    }
    if (witnessSources.contains(ref->name)) return ref->name;
    return std::nullopt;
}

/** The type parameter whose values the array [expr] holds, when code here has a descriptor for it. */
std::optional<std::string> IrGenerator::elementParamOf(const Expr& expr) {
    TypeRef element = elementRefOf(declaredRefOf(expr));
    const TypeRefNamed* ref = element ? as<TypeRefNamed>(element) : nullptr;
    if (!ref || !ref->args.empty() || !witnessSources.contains(ref->name)) return std::nullopt;
    return ref->name;
}

/** `__witness_clone_all(d, items)`: another array, of a clone of each value of [items] as the type descriptor [d] describes. */
IrTopLevel IrGenerator::cloneAllDispatch() {
    IrType number = IrTypes::intType();
    IrType array = make(arena, IrTypeArray{IrTypes::any(), std::nullopt});
    IrExpr copied = var("copied", array);
    IrExpr at = var("at", number);
    IrExpr slot = make(arena, IrExprIndex{copied, at, IrTypes::any()});
    // Lifted out first: what a slot held before belongs to [items].
    IrExpr clone = call("__witness_clone", {var("__descriptor", number), call("__lift", {slot}, IrTypes::any())}, IrTypes::any());
    std::vector<IrStmt> each{
        make(arena, IrStmtIndexAssign{copied, at, clone}),
        make(arena, IrStmtAssignment{"at", make(arena, IrExprBinary{at, IrBinaryOp::ADD, make(arena, IrExprIntLiteral{1}), number})})};
    IrExpr more = make(arena, IrExprBinary{at, IrBinaryOp::LT, make(arena, IrExprMember{copied, "size", number}), IrTypes::boolean()});
    std::vector<IrStmt> body{make(arena, IrStmtVarDecl{"copied", array, call("__blockCopy", {var("__slot0", array)}, array)}),
                             make(arena, IrStmtVarDecl{"at", number, make(arena, IrExprIntLiteral{0})}),
                             make(arena, IrStmtWhile{more, std::move(each)}), make(arena, IrStmtReturn{copied})};
    IrFunction function{"__witness_clone_all", {{"__descriptor", number}, {"__slot0", array}}, array, std::move(body)};
    function.refParams.add(1);
    return make(arena, IrTopLevelFunc{std::move(function)});
}

/**
 * Integer literal [expr] read as a value of the type parameter [ref] names, when
 * that parameter is bounded by `Number`: `return 1` gives a `Double` caller 1.0.
 * None for anything else, and for a literal wider than a `Long`.
 */
IrExpr IrGenerator::numberLiteralAs(const Expr& expr, const TypeRef& ref) {
    if (!numberParamNamed(ref)) return IrExpr{};
    if (const ExprGrouping* g = as<ExprGrouping>(expr); g && !isLongLiteral(expr)) return numberLiteralAs(g->expr, ref);
    // `if c then 1 else x`: each literal branch at the type, the rest as they are.
    if (const ExprIfExpr* e = as<ExprIfExpr>(expr)) {
        if (!readsAsNumber(expr, cast<TypeRefNamed>(stripRef(ref)).name)) return IrExpr{};
        auto branch = [&](const Expr& b) {
            IrExpr literal = numberLiteralAs(b, ref);
            return literal ? literal : lowerExpr(b);
        };
        IrExpr condition = lowerExpr(e->condition);
        IrExpr thenExpr = narrowing(e->condition, true, [&] { return branch(e->thenExpr); });
        IrExpr elseExpr = narrowing(e->condition, false, [&] { return branch(e->elseExpr); });
        return make(arena, IrExprIfExpr{condition, thenExpr, elseExpr, IrTypes::any()});
    }
    if (!isLongLiteral(expr)) return IrExpr{};
    IrExpr value = literalAtDeclaredType(expr, IrTypes::longType());
    if (!value) return IrExpr{};
    const IrExpr& source = *witnessSources.get(cast<TypeRefNamed>(stripRef(ref)).name);
    return witnessCall("__witness_number", {source, value}, IrTypes::any());
}

/**
 * Whether [expr] reads as a value of the `Number` type parameter [param]: one of
 * its values, an integer literal, or an `if` whose two branches each read so.
 */
bool IrGenerator::readsAsNumber(const Expr& expr, const std::string& param) {
    switch (expr.kind()) {
        case ExprKind::Grouping: return readsAsNumber(cast<ExprGrouping>(expr).expr, param);
        case ExprKind::IfExpr: {
            const ExprIfExpr& e = cast<ExprIfExpr>(expr);
            return readsAsNumber(e.thenExpr, param) && readsAsNumber(e.elseExpr, param);
        }
        default: {
            if (isLongLiteral(expr)) return true;
            const TypeRefNamed* n = as<TypeRefNamed>(stripRef(declaredRefOf(expr)));
            return n && n->args.empty() && n->name == param;
        }
    }
}

/** Whether [expr] is an integer literal, maybe negated or in parentheses, that a `Long` holds. */
bool IrGenerator::isLongLiteral(const Expr& expr) {
    switch (expr.kind()) {
        case ExprKind::IntLiteral: return !cast<ExprIntLiteral>(expr).magnitude;
        case ExprKind::Grouping: return isLongLiteral(cast<ExprGrouping>(expr).expr);
        case ExprKind::Unary: return cast<ExprUnary>(expr).op == TokenType::MINUS && isLongLiteral(cast<ExprUnary>(expr).operand);
        default: return false;
    }
}

/** Where [param] is bound to in [pattern], matched against [actual]. */
TypeRef IrGenerator::bindingIn(const TypeRef& pattern, const TypeRef& actual, const std::string& param) {
    TypeRef strippedPattern = stripRef(pattern);
    if (!strippedPattern) return TypeRef{};
    TypeRef p = arrayForm(strippedPattern);
    TypeRef strippedActual = stripRef(actual);
    if (!strippedActual) return TypeRef{};
    TypeRef a = arrayForm(strippedActual);
    const TypeRefNamed* pn = as<TypeRefNamed>(p);
    if (pn && pn->args.empty() && pn->name == param) return a;
    const TypeRefNamed* an = as<TypeRefNamed>(a);
    if (pn && an && pn->args.size() == an->args.size()) {
        for (size_t i = 0; i < pn->args.size(); i++) {
            if (TypeRef found = bindingIn(pn->args[i], an->args[i], param)) return found;
        }
        return TypeRef{};
    }
    const TypeRefArray* pa = as<TypeRefArray>(p);
    const TypeRefArray* aa = as<TypeRefArray>(a);
    if (pa && aa) return bindingIn(pa->element, aa->element, param);
    const TypeRefPointer* pp = as<TypeRefPointer>(p);
    const TypeRefPointer* ap = as<TypeRefPointer>(a);
    if (pp && ap) return bindingIn(pp->inner, ap->inner, param);
    const TypeRefTuple* pt = as<TypeRefTuple>(p);
    const TypeRefTuple* at = as<TypeRefTuple>(a);
    if (pt && at && pt->elements.size() == at->elements.size()) {
        for (size_t i = 0; i < pt->elements.size(); i++) {
            if (TypeRef found = bindingIn(pt->elements[i], at->elements[i], param)) return found;
        }
    }
    return TypeRef{};
}

/** The descriptor for [type], registering it on first use. */
IrExpr IrGenerator::descriptorOf(const IrType& type, const OrderedSet<std::string>& needs, const std::string& what, int32_t line) {
    if (irIs<IrTypeAny>(type)) throw WitnessError{"line " + std::to_string(line) + ": cannot tell which type " + what + " is here; write it"};
    // A type argument naming the enclosing code's own type parameter is described by that code's descriptor.
    if (const IrTypeNamed* n = irAs<IrTypeNamed>(type); n && n->args.empty() && scopeTypeParams.contains(n->name)) {
        TypeRefNamed param;
        param.name = n->name;
        return descriptorOf(TypeRef(make(arena, std::move(param))), needs, what, line);
    }
    std::string key = typeKey(type);
    int32_t id = -1;
    for (size_t i = 0; i < witnessTypes.size(); i++) {
        if (witnessTypes.entries[i].first == key) {
            id = (int32_t)i;
            break;
        }
    }
    if (id < 0) {
        witnessTypes.set(key, type);
        id = (int32_t)witnessTypes.size() - 1;
    }
    OrderedSet<std::string>& recorded = witnessNeeds[id];
    for (const std::string& n : needs) recorded.add(n);
    return make(arena, IrExprIntLiteral{id, IrTypes::intType()});
}

/**
 * The descriptor for a type argument written as [arg]: the enclosing code's own
 * descriptor when it names one of its type parameters, else the concrete type's.
 */
IrExpr IrGenerator::descriptorOf(const TypeRef& arg, const OrderedSet<std::string>& needs, const std::string& what, int32_t line) {
    TypeRef ref = stripRef(arg);
    if (!ref) throw WitnessError{"line " + std::to_string(line) + ": cannot tell which type " + what + " is here; write it"};
    const TypeRefNamed* n = as<TypeRefNamed>(ref);
    if (n && n->args.empty() && scopeTypeParams.contains(n->name)) {
        const IrExpr* source = witnessSources.get(n->name);
        const OrderedSet<std::string>* has = witnessBounds.get(n->name);
        std::string spec = Witnesses::named(needs);
        bool containsAll = true;
        for (const std::string& need : needs) containsAll = containsAll && has && has->contains(need);
        if (!source || !containsAll) {
            throw WitnessError{"line " + std::to_string(line) + ": " + what + " must be " + spec + ", and '" + n->name +
                               "' is not declared to be; add 'where " + n->name + ": " + spec + "'"};
        }
        return *source;
    }
    return descriptorOf(resolveType(ref, scopeTypeParams), needs, what, line);
}

/** Fills a bounded pack's descriptor fields from the type arguments it is built with. */
std::vector<IrExpr> IrGenerator::withDescriptors(const std::string& pack, const std::vector<std::string>& fieldNames,
                                                 const std::vector<IrExpr>& values, const std::vector<TypeRef>& written, int32_t line,
                                                 const std::optional<std::vector<TypeRef>>& inferred /*= std::nullopt*/) {
    auto bounds = packWitnessBounds.find(pack);
    if (bounds == packWitnessBounds.end()) return values;
    std::vector<std::string> params;
    if (auto pp = packTypeParams.find(pack); pp != packTypeParams.end()) params = pp->second;
    std::vector<TypeRef> args = written;
    if (args.empty()) {
        if (const TypeRefNamed* n = as<TypeRefNamed>(stripRef(builtRef)); n && n->name == pack) args = n->args;
    }
    if (args.empty() && inferred) args = *inferred;
    std::vector<IrExpr> filled = values;
    for (const auto& [param, needs] : bounds->second) {
        int64_t index = -1;
        std::string slot = Witnesses::slot(param);
        for (size_t i = 0; i < fieldNames.size(); i++) {
            if (fieldNames[i] == slot) {
                index = (int64_t)i;
                break;
            }
        }
        if (index < 0) continue;
        int64_t at = -1;
        for (size_t i = 0; i < params.size(); i++) {
            if (params[i] == param) {
                at = (int64_t)i;
                break;
            }
        }
        if (at < 0 || (size_t)at >= args.size()) {
            throw WitnessError{"line " + std::to_string(line) + ": cannot tell which type '" + param + "' of '" + pack + "' is here; write the type arguments"};
        }
        filled[(size_t)index] = descriptorOf(args[(size_t)at], needs, "'" + param + "' of '" + pack + "'", line);
    }
    return filled;
}

/**
 * The type argument a call to [decl] gives its type parameter [param]
 * ([typeParams] names them): the one written, else what its arguments were
 * declared as, else what the resolver inferred; none when it says nothing.
 */
TypeRef IrGenerator::calledTypeArg(const FuncDecl* decl, const ExprCall& callExpr, const std::vector<std::string>& typeParams, const std::string& param) {
    int64_t index = -1;
    for (size_t i = 0; i < typeParams.size(); i++) {
        if (typeParams[i] == param) {
            index = (int64_t)i;
            break;
        }
    }
    if (index >= 0 && (size_t)index < callExpr.typeArgs.size() && !isHole(callExpr.typeArgs[(size_t)index])) return callExpr.typeArgs[(size_t)index];
    // A variadic parameter's element type is matched against each argument it takes.
    if (decl) {
        for (size_t i = 0; i < decl->params.size(); i++) {
            const Param& p = decl->params[i];
            TypeRef element = p.type;
            if (p.variadic) {
                const TypeRefArray* a = as<TypeRefArray>(arrayForm(p.type));
                element = a ? a->element : p.type;
            }
            std::vector<Expr> taken;
            if (p.variadic) {
                for (size_t j = i; j < callExpr.args.size(); j++) taken.push_back(callExpr.args[j]);
            } else if (i < callExpr.args.size()) {
                taken.push_back(callExpr.args[i]);
            }
            for (const Expr& arg : taken) {
                TypeRef declared = declaredRefOf(arg);
                if (!declared) continue;
                if (TypeRef bound = bindingIn(element, declared, param)) return bound;
            }
        }
    }
    if (callExpr.inferredTypeArgs && index >= 0 && (size_t)index < callExpr.inferredTypeArgs->size()) return (*callExpr.inferredTypeArgs)[(size_t)index];
    return TypeRef{};
}

/**
 * What the argument passed for [decl]'s first parameter declared as bare
 * [param] lowered to, among [arguments]: a heterogeneous tail prevents a single
 * inferred list, but its fixed prefix still has concrete types. None without one.
 */
IrType IrGenerator::fixedArgumentType(const FuncDecl* decl, const std::string& param, const std::vector<IrExpr>& arguments) {
    if (!decl) return IrType{};
    for (size_t i = 0; i < decl->params.size(); i++) {
        const Param& parameter = decl->params[i];
        const TypeRefNamed* n = as<TypeRefNamed>(stripRef(parameter.type));
        if (!parameter.variadic && n && n->name == param && n->args.empty()) return i < arguments.size() ? typeOf(arguments[i]) : IrType{};
    }
    return IrType{};
}

/**
 * The descriptors a call to bounded [callee] passes, in its parameters' order:
 * from the written type arguments, else from what its arguments were declared
 * as, else from what the resolver inferred.
 */
std::vector<IrExpr> IrGenerator::descriptorArgs(const std::string& callee, const ExprCall& callExpr, const std::vector<std::string>& typeParams,
                                                const std::vector<IrExpr>& arguments) {
    auto bounds = functionWitnessBounds.find(callee);
    if (bounds == functionWitnessBounds.end()) return {};
    const FuncDecl* decl = nullptr;
    if (auto it = functionDecls.find(callee); it != functionDecls.end()) decl = it->second;
    std::vector<IrExpr> out;
    for (const auto& [param, needs] : bounds->second) {
        std::string what = "'" + param + "' of '" + callee + "'";
        if (TypeRef ref = calledTypeArg(decl, callExpr, typeParams, param)) {
            out.push_back(descriptorOf(ref, needs, what, callExpr.line));
        } else {
            IrType type = fixedArgumentType(decl, param, arguments);
            out.push_back(descriptorOf(type ? type : IrTypes::any(), needs, what, callExpr.line));
        }
    }
    return out;
}

/** The descriptors a literal built for [target] passes to its bounded factory. */
std::vector<IrExpr> IrGenerator::factoryDescriptorArgs(const std::string& factory, const IrTypeNamed& target, int32_t line) {
    auto bounds = functionWitnessBounds.find(factory);
    if (bounds == functionWitnessBounds.end()) return {};
    std::vector<std::string> params;
    if (auto it = functionDecls.find(factory); it != functionDecls.end()) params = it->second->typeParams;
    std::vector<TypeRef> expected;
    if (const TypeRefNamed* n = as<TypeRefNamed>(stripRef(builtRef))) expected = n->args;
    std::vector<IrExpr> out;
    for (const auto& [param, needs] : bounds->second) {
        int64_t index = -1;
        for (size_t i = 0; i < params.size(); i++) {
            if (params[i] == param) {
                index = (int64_t)i;
                break;
            }
        }
        IrType concrete = index >= 0 && (size_t)index < target.args.size() ? target.args[(size_t)index] : IrType{};
        if (concrete && irIs<IrTypeAny>(concrete)) concrete = IrType{};
        if (concrete) {
            out.push_back(descriptorOf(concrete, needs, "'" + param + "' of this literal", line));
        } else {
            TypeRef arg = index >= 0 && (size_t)index < expected.size() ? expected[(size_t)index] : TypeRef{};
            out.push_back(descriptorOf(arg, needs, "'" + param + "' of this literal", line));
        }
    }
    return out;
}

/**
 * `__witness_hash(d, v)`, `__witness_equal(d, a, b)` and the rest: one branch per
 * type a descriptor names. Building a branch lowers code, which may describe
 * more - `ArrayList<String>`'s clone passes the descriptor of `String`, cloned
 * in turn - so they are built again until a pass describes nothing new.
 */
std::vector<IrTopLevel> IrGenerator::witnessDispatchFunctions() {
    if (witnessDispatchers.empty()) return {};
    while (true) {
        size_t before = witnessesDescribed();
        std::vector<IrTopLevel> built = witnessDispatchPass();
        if (witnessesDescribed() == before) return built;
    }
}

void IrGenerator::includeRequirements(const std::vector<std::string>& params, const Expr& clause) {
    for (const auto& [param, declared] : Bounds::declared(params, clause)) {
        for (const auto& requirement : declared.items) {
            if (table.lookupSpec(requirement.spec)) requirements.getOrPut(param, {}).add(requirement.spec);
        }
    }
}

IrTopLevel IrGenerator::memberDispatch(const std::string& name, const std::string& spec, const std::string& member) {
    const auto& sig = *table.lookupSpecMethod(spec, member);
    std::vector<IrParam> params{{"__descriptor", IrTypes::intType()}, {"__receiver", IrTypes::any()}};
    for (size_t i = 0; i < sig.paramTypes.size(); ++i) params.emplace_back("__arg" + std::to_string(i), sig.paramTypes[i]);
    std::vector<IrStmt> body;
    for (size_t id = 0; id < witnessTypes.size(); ++id) {
        IrType type = witnessTypes.entries[id].second;
        const auto* pack = irAs<IrTypeNamed>(type);
        std::string owner = pack ? pack->name : toString(type);
        if (!table.conformsTo(owner, spec)) continue;
        auto method = table.lookupMethod(owner, member);
        if (!method) continue;
        std::vector<IrExpr> args{make(arena, IrExprNumCast{var("__receiver", IrTypes::any()), type})};
        for (size_t i = 2; i < params.size(); ++i) args.push_back(var(params[i].first, params[i].second));
        if (pack) {
            for (auto& d : memberDescriptorArgs(*pack, member, static_cast<const TypeRefNamed*>(nullptr), 0)) args.push_back(d);
        }
        IrExpr applied = call(*method, std::move(args), sig.returnType);
        std::vector<IrStmt> branch;
        if (irIs<IrTypeUnit>(sig.returnType)) {
            branch.push_back(make(arena, IrStmtExprStmt{applied}));
            branch.push_back(make(arena, IrStmtReturn{}));
        } else {
            branch.push_back(make(arena, IrStmtReturn{applied}));
        }
        IrExpr key = make(arena, IrExprIntLiteral{describedAs((int32_t)id, type), IrTypes::intType(), std::nullopt, true});
        IrExpr test = make(arena, IrExprBinary{var("__descriptor", IrTypes::intType()), IrBinaryOp::EQ, key, IrTypes::boolean()});
        body.push_back(make(arena, IrStmtIf{test, std::move(branch), std::nullopt}));
    }
    body.push_back(make(arena, IrStmtExprStmt{call("__panic", {make(arena, IrExprStringLiteral{"missing implementation of " + spec + "." + member})},
                                                   IrTypes::nothing())}));
    body.push_back(make(arena, IrStmtReturn{defaultValueForType(sig.returnType)}));
    IrFunction dispatch{name, std::move(params), sig.returnType, std::move(body)};
    dispatch.refParams.add(1);
    return make(arena, IrTopLevelFunc{std::move(dispatch)});
}

/** How much the dispatchers describe: the types, the dispatchers called, and what each type is asked for. */
size_t IrGenerator::witnessesDescribed() {
    size_t count = witnessTypes.size() + witnessDispatchers.size();
    for (const auto& [id, needs] : witnessNeeds) count += needs.size();
    return count;
}

/** One pass of [witnessDispatchFunctions]: all are built, and those the lowered code calls are kept. */
std::vector<IrTopLevel> IrGenerator::witnessDispatchPass() {
    auto dispatch = [&](const std::string& name, const std::string& need, int32_t operands, const IrType& result,
                        const std::function<std::vector<IrStmt>(const std::vector<Expr>&)>& apply) -> IrTopLevel {
        table.pushScope();
        pushNameScope();
        struct Restore {
            IrGenerator& self;
            ~Restore() {
                self.popNameScope();
                self.table.popScope();
            }
        } restore{*this};
        std::string descriptor = registerName("__descriptor");
        table.defineVariable(variable("__descriptor", IrTypes::intType(), false));
        std::vector<std::string> slots;
        for (int32_t i = 0; i < operands; i++) {
            std::string source = "__slot" + std::to_string(i);
            slots.push_back(registerName(source));
            table.defineVariable(variable(source, IrTypes::any(), false));
        }
        // A range's descriptor is made for its order where it is built; `Step` covers every described type that steps.
        std::vector<std::pair<int32_t, IrType>> chosen;
        for (size_t id = 0; id < witnessTypes.size(); id++) {
            const IrType& type = witnessTypes.entries[id].second;
            auto needs = witnessNeeds.find((int32_t)id);
            bool asked = needs != witnessNeeds.end() && needs->second.contains(need);
            if (asked || (need == Witnesses::STEP && strideOf(type))) chosen.emplace_back((int32_t)id, type);
        }
        std::vector<IrStmt> body;
        for (const auto& [id, type] : chosen) {
            std::vector<std::pair<std::string, std::string>> locals;
            for (int32_t i = 0; i < operands; i++) {
                std::string source = "__typed" + std::to_string(id) + "_" + std::to_string(i);
                std::string mangled = registerName(source);
                table.defineVariable(variable(source, type, false));
                locals.emplace_back(source, mangled);
            }
            std::vector<IrStmt> branch;
            for (size_t i = 0; i < locals.size(); i++) branch.push_back(make(arena, IrStmtFinDecl{locals[i].second, type, var(slots[i], IrTypes::any())}));
            std::vector<Expr> operandsAst;
            for (const auto& [source, mangled] : locals) operandsAst.push_back(make(arena, ExprIdentifier{source, 0}));
            std::vector<IrStmt> applied = apply(operandsAst);
            branch.insert(branch.end(), applied.begin(), applied.end());
            body.push_back(make(arena, IrStmtIf{make(arena, IrExprBinary{var(descriptor, IrTypes::intType()), IrBinaryOp::EQ,
                                                                         make(arena, IrExprIntLiteral{id}), IrTypes::boolean()}),
                                                std::move(branch), std::nullopt}));
        }
        body.push_back(make(arena, IrStmtExprStmt{call("__panic", {make(arena, IrExprStringLiteral{"no " + need + " witness for this generic value"})},
                                                       IrTypes::nothing())}));
        body.push_back(make(arena, IrStmtReturn{defaultValueForType(result)}));
        std::vector<IrParam> params{{descriptor, IrTypes::intType()}};
        for (const std::string& s : slots) params.emplace_back(s, IrTypes::any());
        return make(arena, IrTopLevelFunc{IrFunction{name, std::move(params), result, std::move(body)}});
    };
    auto returning = [&](const Expr& expr) -> std::vector<IrStmt> { return {make(arena, IrStmtReturn{lowerExpr(expr)})}; };
    auto memberOf = [&](const Expr& target, const std::string& name) -> Expr {
        ExprMember m;
        m.target = target;
        m.name = name;
        return make(arena, std::move(m));
    };
    auto binary = [&](const Expr& a, TokenType op, const Expr& b) -> Expr { return make(arena, ExprBinary{a, op, b, 0}); };
    auto intLit = [&](int64_t v) -> IrExpr { return make(arena, IrExprIntLiteral{v}); };
    auto ifReturn = [&](const Expr& condition, int64_t value) -> IrStmt {
        return make(arena, IrStmtIf{lowerExpr(condition), {make(arena, IrStmtReturn{intLit(value)})}, std::nullopt});
    };
    std::vector<IrTopLevel> all;
    all.push_back(dispatch("__witness_hash", Witnesses::HASH, 1, IrTypes::ulongType(),
                           [&](const std::vector<Expr>& v) { return returning(memberOf(v[0], "hash")); }));
    all.push_back(dispatch("__witness_equal", Witnesses::EQUAL, 2, IrTypes::boolean(),
                           [&](const std::vector<Expr>& v) { return returning(binary(v[0], TokenType::EQUAL_EQUAL, v[1])); }));
    all.push_back(dispatch("__witness_clone", Witnesses::CLONE, 1, IrTypes::any(), [&](const std::vector<Expr>& v) {
        ExprMethodCall m;
        m.target = v[0];
        m.name = "clone";
        return returning(make(arena, std::move(m)));
    }));
    if (witnessDispatchers.contains("__witness_clone_all")) all.push_back(cloneAllDispatch());
    // -1, 0 or 1 from the type's own `<`, asked both ways.
    all.push_back(dispatch("__witness_compare", Witnesses::ORDER, 2, IrTypes::intType(), [&](const std::vector<Expr>& v) {
        std::vector<IrStmt> out;
        out.push_back(ifReturn(binary(v[0], TokenType::LESS, v[1]), -1));
        out.push_back(ifReturn(binary(v[1], TokenType::LESS, v[0]), 1));
        out.push_back(make(arena, IrStmtReturn{intLit(0)}));
        return out;
    }));
    // -1, 0 or 1 from the type's own `<` and `<=`, and 2 when neither way holds (a NaN).
    all.push_back(dispatch("__witness_partial_compare", Witnesses::PARTIAL_ORDER, 2, IrTypes::intType(), [&](const std::vector<Expr>& v) {
        std::vector<IrStmt> out;
        out.push_back(ifReturn(binary(v[0], TokenType::LESS, v[1]), -1));
        out.push_back(ifReturn(binary(v[1], TokenType::LESS, v[0]), 1));
        out.push_back(ifReturn(binary(v[0], TokenType::LESS_EQUAL, v[1]), 0));
        out.push_back(make(arena, IrStmtReturn{intLit(2)}));
        return out;
    }));
    all.push_back(dispatch("__witness_display", Witnesses::DISPLAY, 1, IrTypes::string(), [&](const std::vector<Expr>& v) {
        return returning(make(arena, ExprStringTemplate{{exprPart(v[0])}, 0}));
    }));
    // Arithmetic as the concrete type computes it. Built only when lowered code
    // calls it: a type may be a `Number` without declaring every operator.
    for (const auto& [name, op] : std::vector<std::pair<std::string, TokenType>>{{"__witness_add", TokenType::PLUS},
                                                                                {"__witness_subtract", TokenType::MINUS},
                                                                                {"__witness_multiply", TokenType::STAR},
                                                                                {"__witness_divide", TokenType::SLASH},
                                                                                {"__witness_remainder", TokenType::PERCENT}}) {
        if (!witnessDispatchers.contains(name)) continue;
        TokenType applied = op;
        all.push_back(dispatch(name, Witnesses::NUMBER, 2, IrTypes::any(),
                               [&](const std::vector<Expr>& v) { return returning(binary(v[0], applied, v[1])); }));
    }
    if (witnessDispatchers.contains("__witness_negate")) {
        all.push_back(dispatch("__witness_negate", Witnesses::NUMBER, 1, IrTypes::any(), [&](const std::vector<Expr>& v) {
            ExprUnary negated;
            negated.op = TokenType::MINUS;
            negated.operand = v[0];
            return returning(make(arena, std::move(negated)));
        }));
    }
    if (witnessDispatchers.contains("__witness_number")) all.push_back(numberDispatch());
    all.push_back(dispatch("__witness_step_unit", Witnesses::STEP, 1, IrTypes::any(),
                           [&](const std::vector<Expr>& v) { return returning(memberOf(v[0], "unit")); }));
    all.push_back(stepMoveDispatch("__witness_step_offset", "offset", make(arena, IrTypeNullable{IrTypes::any()})));
    all.push_back(stepMoveDispatch("__witness_step_reaches", "reaches", IrTypes::boolean()));
    all.push_back(stepMoveDispatch("__witness_step_moved", "moved", IrTypes::any()));
    all.push_back(dispatch("__witness_step_stuck", Witnesses::STEP, 1, IrTypes::string(), [&](const std::vector<Expr>& v) {
        ExprCall c;
        c.callee = "__step_stuck_text";
        c.args = {v[0]};
        return returning(make(arena, std::move(c)));
    }));
    for (const auto& [name, requirement] : requiredMembers) {
        all.push_back(memberDispatch(name, requirement.first, requirement.second));
    }
    all.push_back(dropDispatch());
    all.push_back(elementsDispatch());
    // Built only when lowered code calls it: it lowers the `==` of every type it describes.
    if (witnessDispatchers.contains("__witness_same")) all.push_back(sameDispatch(false));
    if (witnessDispatchers.contains("__witness_same_optional")) all.push_back(sameDispatch(true));
    std::vector<IrTopLevel> out;
    for (const IrTopLevel& t : all) {
        if (witnessDispatchers.contains(cast<IrTopLevelFunc>(t).function.name)) out.push_back(t);
    }
    return out;
}

/** `offset(step, count)` for an erased value, by the concrete type its descriptor names. */
IrTopLevel IrGenerator::stepMoveDispatch(const std::string& name, const std::string& member, const IrType& result) {
    table.pushScope();
    pushNameScope();
    struct Restore {
        IrGenerator& self;
        ~Restore() {
            self.popNameScope();
            self.table.popScope();
        }
    } restore{*this};
    std::string descriptor = registerName("__descriptor");
    table.defineVariable(variable("__descriptor", IrTypes::intType(), false));
    std::string value = registerName("__value");
    table.defineVariable(variable("__value", IrTypes::any(), false));
    std::string step = registerName("__step");
    table.defineVariable(variable("__step", IrTypes::any(), false));
    std::string count = registerName("__count");
    table.defineVariable(variable("__count", IrTypes::longType(), false));
    std::vector<IrStmt> body;
    for (size_t idx = 0; idx < witnessTypes.size(); idx++) {
        IrType type = witnessTypes.entries[idx].second;
        IrType stride = strideOf(type);
        if (!stride) continue;
        std::string id = std::to_string(idx);
        std::string typedValue = registerName("__typed" + id + "_value");
        table.defineVariable(variable("__typed" + id + "_value", type, false));
        std::string typedStep = registerName("__typed" + id + "_step");
        table.defineVariable(variable("__typed" + id + "_step", stride, false));
        ExprMethodCall m;
        m.target = make(arena, ExprIdentifier{"__typed" + id + "_value", 0});
        m.name = member;
        m.args = {make(arena, ExprIdentifier{"__typed" + id + "_step", 0}), make(arena, ExprIdentifier{"__count", 0})};
        IrExpr moved = lowerExpr(make(arena, std::move(m)));
        body.push_back(make(arena, IrStmtIf{make(arena, IrExprBinary{var(descriptor, IrTypes::intType()), IrBinaryOp::EQ,
                                                                     make(arena, IrExprIntLiteral{(int64_t)idx}), IrTypes::boolean()}),
                                            {make(arena, IrStmtFinDecl{typedValue, type, var(value, IrTypes::any())}),
                                             make(arena, IrStmtFinDecl{typedStep, stride, var(step, IrTypes::any())}), make(arena, IrStmtReturn{moved})},
                                            std::nullopt}));
    }
    body.push_back(make(arena, IrStmtExprStmt{call("__panic", {make(arena, IrExprStringLiteral{"no Step witness for this generic value"})}, IrTypes::nothing())}));
    body.push_back(make(arena, IrStmtReturn{defaultValueForType(result)}));
    return make(arena, IrTopLevelFunc{IrFunction{name,
                                                 {{descriptor, IrTypes::intType()}, {value, IrTypes::any()}, {step, IrTypes::any()}, {count, IrTypes::longType()}},
                                                 result,
                                                 std::move(body)}});
}

/**
 * `__witness_number(d, v)`: the integer literal [v] as a value of the type [d]
 * names, for a numeric type bounded by `Number`. A literal fits a `Long`.
 */
IrTopLevel IrGenerator::numberDispatch() {
    table.pushScope();
    pushNameScope();
    struct Restore {
        IrGenerator& self;
        ~Restore() {
            self.popNameScope();
            self.table.popScope();
        }
    } restore{*this};
    std::string descriptor = registerName("__descriptor");
    table.defineVariable(variable("__descriptor", IrTypes::intType(), false));
    std::string value = registerName("__value");
    table.defineVariable(variable("__value", IrTypes::longType(), false));
    std::vector<IrStmt> body;
    for (size_t id = 0; id < witnessTypes.size(); id++) {
        const IrType& type = witnessTypes.entries[id].second;
        auto needs = witnessNeeds.find((int32_t)id);
        if (needs == witnessNeeds.end() || !needs->second.contains(Witnesses::NUMBER) || !IrTypes::isNumeric(type)) continue;
        IrExpr converted = make(arena, IrExprNumCast{var(value, IrTypes::longType()), type});
        body.push_back(make(arena, IrStmtIf{make(arena, IrExprBinary{var(descriptor, IrTypes::intType()), IrBinaryOp::EQ,
                                                                     make(arena, IrExprIntLiteral{(int64_t)id}), IrTypes::boolean()}),
                                            {make(arena, IrStmtReturn{converted})}, std::nullopt}));
    }
    body.push_back(make(arena, IrStmtExprStmt{call("__panic", {make(arena, IrExprStringLiteral{"no Number witness for this generic value"})}, IrTypes::nothing())}));
    body.push_back(make(arena, IrStmtReturn{defaultValueForType(IrTypes::any())}));
    return make(arena, IrTopLevelFunc{IrFunction{"__witness_number", {{descriptor, IrTypes::intType()}, {value, IrTypes::longType()}}, IrTypes::any(),
                                                 std::move(body)}});
}

/** The `S` of [type]'s `Step<S>`, or none when it does not step. */
IrType IrGenerator::strideOf(const IrType& type) {
    std::string name = toString(type);
    for (const TraitConformance& c : table.allConformances()) {
        if (c.typeName == name && substringAfterLast(c.contractName, "__") == Witnesses::STEP) {
            if (c.typeArgs.empty()) return type;
            return resolveType(c.typeArgs[0], {});
        }
    }
    return IrType{};
}

/**
 * `==` and `hash` for each tuple, array and optional type a program compares or
 * hashes, and `==` for each variant enum, that is not built yet. A
 * helper's body may ask for another (a tuple of tuples), so this runs until
 * none is new.
 */
std::vector<IrTopLevel> IrGenerator::structuralFunctions() {
    std::vector<IrTopLevel> emitted;
    while (structuralBuilt < structuralHelpers.size()) {
        StructuralHelper helper = structuralHelpers.entries[structuralBuilt++].second;
        emitted.push_back(structuralFunction(helper));
    }
    return emitted;
}

IrTopLevel IrGenerator::structuralFunction(const StructuralHelper& helper) {
    table.pushScope();
    pushNameScope();
    struct Restore {
        IrGenerator& self;
        ~Restore() {
            self.popNameScope();
            self.table.popScope();
        }
    } restore{*this};
    auto local = [&](const std::string& source, const IrType& type, bool mutable_ = false) {
        std::string mangled = registerName(source);
        table.defineVariable(variable(source, type, mutable_));
        return mangled;
    };
    auto ref = [&](const std::string& source) -> Expr { return make(arena, ExprIdentifier{source, 0}); };
    const IrType& type = helper.type;
    auto part = [&](const std::string& source, const Expr& at) -> Expr {
        if (irIs<IrTypeTuple>(type)) {
            ExprMember m;
            m.target = ref(source);
            m.name = std::to_string(cast<ExprIntLiteral>(at).value);
            return make(arena, std::move(m));
        }
        return make(arena, ExprIndex{ref(source), at, 0, 0});
    };
    auto intAst = [&](int64_t v) -> Expr { return make(arena, ExprIntLiteral{v, 0}); };
    auto intLit = [&](int64_t v, const IrType& t) -> IrExpr { return make(arena, IrExprIntLiteral{v, t}); };
    if (helper.kind == StructuralKind::EQUAL) {
        std::string left = local("__left", type);
        std::string right = local("__right", type);
        auto equal = [&](const Expr& at) { return lowerExpr(make(arena, ExprBinary{part("__left", at), TokenType::EQUAL_EQUAL, part("__right", at), 0})); };
        std::vector<IrStmt> body;
        if (const IrTypeTuple* t = irAs<IrTypeTuple>(type)) {
            IrExpr all;
            for (size_t i = 0; i < t->elements.size(); i++) {
                IrExpr next = equal(intAst((int64_t)i));
                all = all ? IrExpr(make(arena, IrExprBinary{all, IrBinaryOp::AND, next, IrTypes::boolean()})) : next;
            }
            body.push_back(make(arena, IrStmtReturn{all ? all : IrExpr(make(arena, IrExprBoolLiteral{true}))}));
        } else if (const IrTypeNullable* optional = irAs<IrTypeNullable>(type)) {
            body = optionalEqualBody(*optional, var(left, type), var(right, type));
        } else if (const IrTypeNamed* variant = irAs<IrTypeNamed>(type)) {
            body = variantEqualBody(*variant, var(left, type), var(right, type));
        } else {
            std::string index = local("__index", IrTypes::intType(), true);
            auto size = [&](const std::string& name) -> IrExpr { return make(arena, IrExprMember{var(name, type), "size", IrTypes::intType()}); };
            IrExpr falseLit = make(arena, IrExprBoolLiteral{false});
            body.push_back(make(arena, IrStmtIf{make(arena, IrExprBinary{size(left), IrBinaryOp::NEQ, size(right), IrTypes::boolean()}),
                                                {make(arena, IrStmtReturn{falseLit})}, std::nullopt}));
            body.push_back(make(arena, IrStmtVarDecl{index, IrTypes::intType(), intLit(0, IrTypes::intType())}));
            std::vector<IrStmt> loop{
                make(arena, IrStmtIf{make(arena, IrExprUnary{IrUnaryOp::NOT, equal(ref("__index")), IrTypes::boolean()}),
                                     {make(arena, IrStmtReturn{make(arena, IrExprBoolLiteral{false})})}, std::nullopt}),
                make(arena, IrStmtAssignment{index, make(arena, IrExprBinary{var(index, IrTypes::intType()), IrBinaryOp::ADD, intLit(1, IrTypes::intType()),
                                                                             IrTypes::intType()})}),
            };
            body.push_back(make(arena, IrStmtWhile{make(arena, IrExprBinary{var(index, IrTypes::intType()), IrBinaryOp::LT, size(left), IrTypes::boolean()}),
                                                   std::move(loop)}));
            body.push_back(make(arena, IrStmtReturn{make(arena, IrExprBoolLiteral{true})}));
        }
        // Both are borrowed: comparing reads, it never takes.
        IrFunction f{helper.name, {{left, type}, {right, type}}, IrTypes::boolean(), std::move(body)};
        f.refParams.add(0);
        f.refParams.add(1);
        return make(arena, IrTopLevelFunc{std::move(f)});
    }
    if (helper.kind == StructuralKind::FIND) {
        // The index of the first element that equals the one looked for, -1 where there is none.
        const IrType& element = irCast<IrTypeArray>(type).element;
        std::string all = local("__all", type);
        std::string one = local("__one", element);
        std::string index = local("__index", IrTypes::intType(), true);
        IrExpr at = var(index, IrTypes::intType());
        IrExpr size = make(arena, IrExprMember{var(all, type), "size", IrTypes::intType()});
        IrExpr found = make(arena, IrExprIndex{var(all, type), at, element});
        std::vector<std::pair<std::string, IrType>> params{{all, type}, {one, element}};
        std::vector<IrStmt> loop;
        IrExpr same;
        if (heldErased(element)) {
            // The caller says which type the elements are of, as it does to compare two of them.
            params.emplace_back(local("__descriptor", IrTypes::intType()), IrTypes::intType());
            const char* dispatch = irIs<IrTypeNullable>(element) ? "__witness_same_optional" : "__witness_same";
            same = witnessCall(dispatch, {var(params.back().first, IrTypes::intType()), found, var(one, element)}, IrTypes::boolean());
        } else {
            same = equalAs(loop, element, found, var(one, element), "__part");
        }
        loop.push_back(make(arena, IrStmtIf{same, {make(arena, IrStmtReturn{at})}, std::nullopt}));
        loop.push_back(make(arena, IrStmtAssignment{index, make(arena, IrExprBinary{at, IrBinaryOp::ADD, intLit(1, IrTypes::intType()), IrTypes::intType()})}));
        std::vector<IrStmt> body{
            make(arena, IrStmtVarDecl{index, IrTypes::intType(), intLit(0, IrTypes::intType())}),
            make(arena, IrStmtWhile{make(arena, IrExprBinary{at, IrBinaryOp::LT, size, IrTypes::boolean()}), std::move(loop)}),
            make(arena, IrStmtReturn{intLit(-1, IrTypes::intType())}),
        };
        IrFunction f{helper.name, std::move(params), IrTypes::intType(), std::move(body)};
        f.refParams.add(0);
        f.refParams.add(1);
        return make(arena, IrTopLevelFunc{std::move(f)});
    }
    // The mix a derived `hash` uses for a pack's fields: order matters.
    std::string value = local("__value", type);
    auto mixed = [&](const IrExpr& acc, const Expr& at) -> IrExpr {
        IrExpr hashed = lowerExpr([&] {
            ExprMember m;
            m.target = part("__value", at);
            m.name = "hash";
            return Expr(make(arena, std::move(m)));
        }());
        return make(arena, IrExprBinary{make(arena, IrExprBinary{acc, IrBinaryOp::MUL, intLit(31, IrTypes::ulongType()), IrTypes::ulongType()}),
                                        IrBinaryOp::ADD, hashed, IrTypes::ulongType()});
    };
    IrExpr seed = intLit(17, IrTypes::ulongType());
    std::vector<IrStmt> body;
    if (const IrTypeTuple* t = irAs<IrTypeTuple>(type)) {
        IrExpr acc = seed;
        for (size_t i = 0; i < t->elements.size(); i++) acc = mixed(acc, intAst((int64_t)i));
        body.push_back(make(arena, IrStmtReturn{acc}));
    } else if (const IrTypeNullable* optional = irAs<IrTypeNullable>(type)) {
        // An absent value hashes to 0.
        IrExpr absent = make(arena, IrExprBinary{var(value, type), IrBinaryOp::EQ, var("__null", IrTypes::any()), IrTypes::boolean()});
        body.push_back(make(arena, IrStmtIf{absent, {make(arena, IrStmtReturn{intLit(0, IrTypes::ulongType())})}, std::nullopt}));
        std::string held = local("__held", optional->inner);
        body.push_back(make(arena, IrStmtFinDecl{held, optional->inner, make(arena, IrExprNumCast{var(value, type), optional->inner})}));
        ExprMember hash;
        hash.target = ref("__held");
        hash.name = "hash";
        body.push_back(make(arena, IrStmtReturn{lowerExpr(make(arena, std::move(hash)))}));
    } else {
        std::string hash = local("__hash", IrTypes::ulongType(), true);
        std::string index = local("__index", IrTypes::intType(), true);
        body.push_back(make(arena, IrStmtVarDecl{hash, IrTypes::ulongType(), seed}));
        body.push_back(make(arena, IrStmtVarDecl{index, IrTypes::intType(), intLit(0, IrTypes::intType())}));
        std::vector<IrStmt> loop{
            make(arena, IrStmtAssignment{hash, mixed(var(hash, IrTypes::ulongType()), ref("__index"))}),
            make(arena, IrStmtAssignment{index, make(arena, IrExprBinary{var(index, IrTypes::intType()), IrBinaryOp::ADD, intLit(1, IrTypes::intType()),
                                                                         IrTypes::intType()})}),
        };
        body.push_back(make(arena, IrStmtWhile{make(arena, IrExprBinary{var(index, IrTypes::intType()), IrBinaryOp::LT,
                                                                        make(arena, IrExprMember{var(value, type), "size", IrTypes::intType()}),
                                                                        IrTypes::boolean()}),
                                               std::move(loop)}));
        body.push_back(make(arena, IrStmtReturn{var(hash, IrTypes::ulongType())}));
    }
    IrFunction f{helper.name, {{value, type}}, IrTypes::ulongType(), std::move(body)};
    f.refParams.add(0);
    return make(arena, IrTopLevelFunc{std::move(f)});
}

}  // namespace azora
