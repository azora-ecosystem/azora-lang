// MonoContext, first half: instantiation of
// packs and functions, const-generic and static members, impl specialization,
// and the expansion of loops over reflected fields.
#include "semantic/mono_context.h"

#include "base/collections.h"
#include "base/failure.h"
#include "base/text.h"
#include "frontend/ast_util.h"
#include "frontend/lexer.h"
#include "frontend/operators.h"
#include "frontend/parser.h"
#include "semantic/constraints.h"
#include "semantic/decorator_metadata.h"
#include "semantic/variadic_monomorphizer.h"
#include "stdlib/az_stdlib.h"

#include <algorithm>

namespace azora {

using namespace mono;

namespace mono {

TypeMap zipToMap(const std::vector<std::string>& names, const std::vector<TypeRef>& types) {
    TypeMap out;
    size_t n = std::min(names.size(), types.size());
    for (size_t i = 0; i < n; i++) out.set(names[i], types[i]);
    return out;
}

TypeMap plus(TypeMap a, const TypeMap& b) {
    for (const auto& [name, ref] : b) a.set(name, ref);
    return a;
}

OrderedMap<std::string, int64_t> constsOf(const TypeMap& bindings) {
    OrderedMap<std::string, int64_t> out;
    for (const auto& [name, ref] : bindings) {
        if (const TypeRefConst* c = as<TypeRefConst>(ref)) out.set(name, c->value);
    }
    return out;
}

}  // namespace mono

namespace {

/** TypeRef.Const.unresolved: a variant whose enum has not been seen yet. */
bool isUnresolved(const TypeRef& ref) {
    const TypeRefConst* c = as<TypeRefConst>(ref);
    return c && c->value == INT64_MIN && c->label;
}


/** [params] with each type mapped through [f]. */
template <class F>
std::vector<Param> mapParamTypes(const std::vector<Param>& params, F&& f) {
    std::vector<Param> out;
    out.reserve(params.size());
    for (const Param& p : params) {
        Param c = p;
        c.type = f(p.type);
        out.push_back(std::move(c));
    }
    return out;
}

/** The variadic parameter of [typeParams] bound to the arguments it stands for, when there are enough. */
OrderedMap<std::string, std::vector<TypeRef>> tailPack(const std::vector<std::string>& typeParams,
                                                       const std::vector<TypeRef>& arguments) {
    OrderedMap<std::string, std::vector<TypeRef>> out;
    if (!typeParams.empty() && arguments.size() >= typeParams.size()) {
        out.set(typeParams.back(), std::vector<TypeRef>(arguments.begin() + (std::ptrdiff_t)(typeParams.size() - 1), arguments.end()));
    }
    return out;
}

void append(std::vector<Stmt>& out, const std::vector<Stmt>& more) { out.insert(out.end(), more.begin(), more.end()); }

}  // namespace

// ---------------------------------------------------------------------------
// Instantiation
// ---------------------------------------------------------------------------

std::vector<TypeRef> MonoContext::resolveVariantArguments(const TopLevelPack& tpl, const std::vector<TypeRef>& arguments) {
    if (std::none_of(arguments.begin(), arguments.end(), isUnresolved)) return arguments;
    std::vector<TypeRef> out;
    out.reserve(arguments.size());
    for (size_t index = 0; index < arguments.size(); index++) {
        const TypeRef& argument = arguments[index];
        if (!isUnresolved(argument)) {
            out.push_back(argument);
            continue;
        }
        const std::string& variant = *cast<TypeRefConst>(argument).label;
        // The parameter it is given to says which enum's variant it is.
        const std::string* declared = index < tpl.typeParams.size() ? tpl.constEnums.get(tpl.typeParams[index]) : nullptr;
        if (const std::vector<std::string>* variants = declared ? enumVariants.get(*declared) : nullptr) {
            auto at = std::find(variants->begin(), variants->end(), variant);
            if (at == variants->end()) fail("'" + *declared + "' has no variant '." + variant + "'");
            out.push_back(make(arena, TypeRefConst{at - variants->begin(), variant}));
            continue;
        }
        std::vector<std::string> owners;
        const std::vector<std::string>* only = nullptr;
        for (const auto& [name, variants] : enumVariants) {
            if (contains(variants, variant)) {
                owners.push_back(name);
                if (!only) only = &variants;
            }
        }
        if (owners.size() == 1) {
            int64_t position = std::find(only->begin(), only->end(), variant) - only->begin();
            out.push_back(make(arena, TypeRefConst{position, variant}));
        } else if (owners.empty()) {
            fail("no declared enum has a variant '." + variant + "'");
        } else {
            std::sort(owners.begin(), owners.end(),
                      [](const std::string& a, const std::string& b) { return compareUtf16(a, b) < 0; });
            fail("'." + variant + "' is ambiguous between " + join(owners, ", ") + "; qualify it, as in '" + owners[0] + "." +
                 variant + "'");
        }
    }
    return out;
}

void MonoContext::checkConstraints(const std::string& what, const Expr& clause, const std::optional<std::string>& variadicParam,
                                   const std::vector<TypeRef>& args, const TopLevelPack* declaration /*= nullptr*/) {
    if (!clause) return;
    std::vector<std::string> params;
    if (declaration) {
        params = declaration->typeParams;
    } else if (variadicParam) {
        params = {*variadicParam};
    }
    ConstraintEvaluator::Bindings bound = ConstraintEvaluator::bindingsFor(arena, params, variadicParam, args);
    if (bound.empty()) return;
    ConstraintEvaluator::Outcome outcome = ConstraintEvaluator::evaluate(arena, clause, bound, nullptr);
    if (outcome.kind == ConstraintEvaluator::Outcome::Kind::Violated) {
        fail(what + " does not satisfy its 'where' clause: " + outcome.text);
    }
}

std::string MonoContext::instantiatePack(const std::string& templateName, const std::vector<TypeRef>& supplied) {
    TopLevelPack* const* found = packTemplates.get(templateName);
    if (!found) return templateName;
    const TopLevelPack& tpl = **found;
    // A const parameter the use site omitted takes its declared default.
    std::vector<TypeRef> args = resolveVariantArguments(tpl, specializer.withDefaults(tpl, supplied));
    // `Vec<T, N>` inside another generic has chosen no layout, so it stays on the template.
    if (!tpl.variadicParam && !specializer.keyForRefs(tpl, args)) return templateName;
    std::string mangled = MonoNames::mangle(templateName, args);
    // A specialization emitted by an earlier run is already a declared pack.
    if (!packs.contains(mangled) && !plainPackFields.contains(mangled)) {
        checkConstraints(tpl.variadicParam ? "variadic pack '" + templateName + "'" : "'" + templateName + "'", tpl.whereClause,
                         tpl.variadicParam, args, &tpl);
        std::vector<TypeRef> concreteArgs;
        concreteArgs.reserve(args.size());
        for (const TypeRef& arg : args) concreteArgs.push_back(rewriteType(arg));
        packArguments.set(mangled, concreteArgs);
        TopLevelPack* pack = expandPack(mangled, tpl, concreteArgs);
        packs.set(mangled, pack);
        if (const std::string* ns = typeNamespaces.get(templateName)) generatedPackNamespaces.set(mangled, *ns);
        specializedFrom.set(mangled, templateName);
    }
    return mangled;
}

std::string MonoContext::instantiateFunc(const std::string& templateName, const std::vector<TypeRef>& elementTypes) {
    TopLevelFunc* const* found = funcTemplates.get(templateName);
    if (!found) return templateName;
    const FuncDecl& decl = (*found)->decl;
    std::string mangled = MonoNames::mangle(templateName, elementTypes);
    if (!funcs.contains(mangled)) {
        checkConstraints("variadic function '" + templateName + "'", decl.whereClause, decl.variadicParam, elementTypes);
        std::string packName = returnedVariadicPackName(decl).value_or(templateName);
        std::string packMangled = instantiatePack(packName, elementTypes);
        TopLevelFunc* func = expandFunc(mangled, decl, elementTypes, packMangled);
        funcs.set(mangled, func);
    }
    return mangled;
}

std::optional<std::string> MonoContext::returnedVariadicPackName(const FuncDecl& decl) const {
    const TypeRefNamed* ref = as<TypeRefNamed>(decl.returnType.ref);
    if (ref && ref->variadic && packTemplates.contains(ref->name)) return ref->name;
    return std::nullopt;
}

TypeRef MonoContext::substituteParams(const TypeRef& ref, const TypeMap& bound) {
    // A variadic parameter is replaced by every argument it stands for.
    if (const TypeRefNamed* n = as<TypeRefNamed>(ref)) {
        // Inside a member of `Vec<T, N>` a bare `Vec` is that specialization, and `Vec<Double, N>` another one.
        bool application = !n->args.empty() && packTemplates.contains(n->name);
        const TypeRef* value = application ? nullptr : bound.get(n->name);
        if (value) return *value;
        std::vector<TypeRef> args;
        for (const TypeRef& arg : spreadPacks(n->args)) args.push_back(substituteParams(arg, bound));
        return edit<TypeRefNamed>(arena, ref, [&](TypeRefNamed& c) { c.args = std::move(args); });
    }
    return mapChildren(
        arena, ref, [&](const TypeRef& t) { return substituteParams(t, bound); },
        [&](const std::vector<TypeRef>& ts) { return spreadPacks(ts); }, false);
}

TypeAnnotation MonoContext::substituteParams(const TypeAnnotation& annotation, const TypeMap& bound) {
    return annotation.isExplicit() ? explicitType(substituteParams(annotation.ref, bound)) : annotation;
}

TopLevelPack* MonoContext::expandPack(const std::string& mangled, const TopLevelPack& tpl, const std::vector<TypeRef>& args) {
    bool enforce = std::any_of(tpl.annotations.begin(), tpl.annotations.end(),
                               [](const Annotation& a) { return a.name == "EnforceNumFields"; });
    // A variadic pack generates its fields from the element types; a pack with
    // conditional fields selects from its own, through PackSpecializer.
    std::vector<PackField> fields;
    if (tpl.variadicParam) {
        fields = expandFields(tpl, args);
    } else {
        std::optional<PackSpecializer::Key> key = specializer.keyForRefs(tpl, args);
        if (!key) {
            for (const PackField& f : tpl.fields) {
                PackField c = f;
                c.type = rewriteType(f.type);
                fields.push_back(std::move(c));
            }
        } else {
            TypeMap substitution = zipToMap(tpl.typeParams, args);
            std::vector<PackField> specialized = specializer.specializeForRefs(*key, tpl, args).fields;
            for (const PackField& f : specialized) {
                PackField c = f;
                c.type = rewriteType(substituteParams(f.type, substitution));
                c.condition = Expr{};
                fields.push_back(std::move(c));
            }
        }
    }
    TopLevelPack pack;
    pack.name = mangled;
    pack.fields = std::move(fields);
    pack.line = tpl.line;
    pack.column = tpl.column;
    if (enforce) {
        Annotation annotation;
        annotation.name = "EnforceNumFields";
        pack.annotations = {annotation};
    } else {
        pack.annotations = tpl.annotations;
    }
    pack.visibility = tpl.visibility;
    return make(arena, std::move(pack));
}

std::vector<PackField> MonoContext::expandFields(const TopLevelPack& tpl, const std::vector<TypeRef>& args) {
    std::vector<PackField> out;
    for (const PackField& f : tpl.fields) {
        PackField c = f;
        c.type = rewriteType(f.type);
        out.push_back(std::move(c));
    }
    // The parameters before the variadic one take an argument each, and have no field.
    size_t fixed = tpl.typeParams.empty() ? 0 : tpl.typeParams.size() - 1;
    for (const VariadicFieldTemplate& t : tpl.fieldTemplates) {
        for (size_t at = fixed; at < args.size(); at++) {
            const TypeRef& argType = args[at];
            size_t i = at - fixed;
            for (const TplField& f : t.fields) {
                std::string name = startsWith(f.name, "$index") ? str((int)i) : f.name;
                TypeRef type = rewriteType(substituteLoopVar(f.type, t.loopVar, argType));
                out.push_back(PackField{name, type, true, Expr{}});
            }
            // `mixin "$index: $Ty"` - interpolate the comptime bindings, parse as a field.
            for (const ExprStringTemplate* mixin : t.mixins) {
                PackField field = parseMixinField(renderMixin(*mixin, t, (int32_t)i, argType));
                TypeRef type = rewriteType(field.type);
                out.push_back(PackField{field.name, type, true, Expr{}});
            }
        }
    }
    return out;
}

std::string MonoContext::renderMixin(const ExprStringTemplate& tpl, const VariadicFieldTemplate& fieldTemplate, int32_t index,
                                     const TypeRef& argType) {
    std::string out;
    for (const StringTemplatePart& part : tpl.parts) {
        if (part.isLiteral) {
            out += part.text;
            continue;
        }
        const ExprIdentifier* id = as<ExprIdentifier>(part.expr);
        if (id && id->name == "index") {
            out += str(index);
        } else if (id && id->name == fieldTemplate.loopVar) {
            out += renderType(argType);
        } else {
            fail("mixin references unknown comptime '$" + (id ? id->name : std::string("null")) + "' in variadic template");
        }
    }
    return out;
}

std::string MonoContext::renderType(const TypeRef& type) {
    auto joined = [&](const std::vector<TypeRef>& types, const char* separator) {
        std::string out;
        for (size_t i = 0; i < types.size(); i++) {
            if (i > 0) out += separator;
            out += renderType(types[i]);
        }
        return out;
    };
    switch (type.kind()) {
        case TypeRefKind::Named: {
            const TypeRefNamed& n = cast<TypeRefNamed>(type);
            return n.args.empty() ? n.name : n.name + "<" + joined(n.args, ", ") + ">";
        }
        case TypeRefKind::Array: return "[" + renderType(cast<TypeRefArray>(type).element) + "]";
        case TypeRefKind::Map: {
            const TypeRefMap& m = cast<TypeRefMap>(type);
            return "Map<" + renderType(m.key) + ", " + renderType(m.value) + ">";
        }
        case TypeRefKind::Set: return "Set<" + renderType(cast<TypeRefSet>(type).element) + ">";
        case TypeRefKind::Tuple: return "(" + joined(cast<TypeRefTuple>(type).elements, ", ") + ")";
        case TypeRefKind::Nullable: return renderType(cast<TypeRefNullable>(type).inner) + "?";
        case TypeRefKind::Pointer: return renderType(cast<TypeRefPointer>(type).inner) + "*";
        case TypeRefKind::Function: {
            const TypeRefFunction& f = cast<TypeRefFunction>(type);
            std::string out = surfaceName(f.kind);
            if (!f.receivers.empty()) out += "[" + joined(f.receivers, ", ") + "]";
            if (!f.params.empty()) out += "(" + joined(f.params, ", ") + ")";
            out += " -> ";
            out += renderType(f.ret);
            return out;
        }
        case TypeRefKind::Failable: {
            const TypeRefFailable& f = cast<TypeRefFailable>(type);
            if (f.errSets.size() == 1) return renderType(f.ok) + "!" + f.errSets[0];
            return renderType(f.ok) + "![" + join(f.errSets, ", ") + "]";
        }
        // Re-parsed, so a borrow is written the way the language spells one.
        case TypeRefKind::Reference: {
            const TypeRefReference& r = cast<TypeRefReference>(type);
            std::string out = renderType(r.inner);
            out += r.kind == RefKind::MUTABLE ? '!' : '&';
            if (!r.origins.empty()) out += "|" + join(r.origins, ", ") + "|";
            return out;
        }
        case TypeRefKind::Const: return str((long long)cast<TypeRefConst>(type).value);
        default: AZORA_UNREACHABLE();
    }
}

PackField MonoContext::parseMixinField(const std::string& rendered) {
    std::string source = "@EnforceNumFields\npack __mixin { " + rendered + " }";
    Parser parser(arena, Lexer(source).tokenize(), nullptr, nullptr, true);
    Program program = parser.parse();
    for (const TopLevel& item : program.items) {
        if (const TopLevelPack* pack = as<TopLevelPack>(item)) return first(pack->fields);
    }
    fail("mixin '" + rendered + "' did not produce a field");
}

TypeRef MonoContext::substituteLoopVar(const TypeRef& type, const std::string& loopVar, const TypeRef& replacement) {
    if (const TypeRefNamed* n = as<TypeRefNamed>(type)) {
        if (n->name == loopVar && n->args.empty()) return replacement;
        std::vector<TypeRef> args;
        for (const TypeRef& arg : n->args) args.push_back(substituteLoopVar(arg, loopVar, replacement));
        return edit<TypeRefNamed>(arena, type, [&](TypeRefNamed& c) { c.args = std::move(args); });
    }
    return mapChildren(
        arena, type, [&](const TypeRef& t) { return substituteLoopVar(t, loopVar, replacement); }, asWritten, true);
}

TopLevelFunc* MonoContext::expandFunc(const std::string& mangled, const FuncDecl& tpl, const std::vector<TypeRef>& elementTypes,
                                      const std::string& packMangled) {
    std::vector<Param> params;
    for (size_t i = 0; i < elementTypes.size(); i++) {
        Param p;
        p.name = "_" + str((int)i);
        p.type = rewriteType(elementTypes[i]);
        params.push_back(std::move(p));
    }
    std::vector<Expr> ctorArgs;
    for (size_t i = 0; i < elementTypes.size(); i++) {
        ctorArgs.push_back(make(arena, ExprIdentifier{"_" + str((int)i), tpl.line, tpl.column, 2}));
    }
    ExprCall call;
    call.callee = packMangled;
    call.args = std::move(ctorArgs);
    call.line = tpl.line;
    call.column = tpl.column;
    call.length = 1;
    StmtReturn ret;
    ret.value = make(arena, std::move(call));
    ret.line = tpl.line;
    ret.column = tpl.column;
    ret.length = 0;
    FuncDecl decl;
    decl.name = mangled;
    decl.params = std::move(params);
    decl.returnType = explicitType(named(arena, packMangled));
    decl.body = {make(arena, std::move(ret))};
    decl.isInline = false;
    decl.line = tpl.line;
    decl.column = tpl.column;
    return make(arena, TopLevelFunc{decl});
}

// ---------------------------------------------------------------------------
// Reflection on ordinary packs; const-generic members
// ---------------------------------------------------------------------------

TopLevel MonoContext::expandPlainImplReflection(const TopLevel& item,
                                                const std::unordered_map<std::string, TopLevelPack*>& firstPacks) {
    // A free function or a test has no `Self`, but `reflect<Point>.fields` names its pack outright.
    if (const TopLevelFunc* func = as<TopLevelFunc>(item)) {
        if (funcTemplates.contains(func->decl.name)) return item;
        std::vector<Stmt> body = expandReflectedFields(func->decl.body, {});
        return edit<TopLevelFunc>(arena, item, [&](TopLevelFunc& c) { c.decl.body = std::move(body); });
    }
    if (is<TopLevelTest>(item)) {
        std::vector<Stmt> body = expandReflectedFields(cast<TopLevelTest>(item).body, {});
        return edit<TopLevelTest>(arena, item, [&](TopLevelTest& c) { c.body = std::move(body); });
    }
    const TopLevelImpl* impl = as<TopLevelImpl>(item);
    if (!impl) return item;
    if (packTemplates.contains(impl->typeName)) return item;
    auto pack = firstPacks.find(impl->typeName);
    if (pack == firstPacks.end()) return item;
    const std::vector<PackField>& fields = pack->second->fields;
    if (fields.empty()) return item;
    std::vector<FuncDecl> methods;
    for (const FuncDecl& method : impl->methods) {
        FuncDecl c = method;
        c.body = expandReflectedFields(method.body, fields);
        methods.push_back(std::move(c));
    }
    return edit<TopLevelImpl>(arena, item, [&](TopLevelImpl& c) { c.methods = std::move(methods); });
}

TopLevel MonoContext::takeConstGenericMembers(const TopLevel& item) {
    const TopLevelImpl* impl = as<TopLevelImpl>(item);
    if (!impl) return item;
    // A member of a monomorphised pack is expanded by expandImpls instead.
    if (packTemplates.contains(impl->typeName)) return item;
    if (closedTraitApplication(*impl)) {
        awaitingSpecialization.push_back(as<TopLevelImpl>(item));
        return TopLevel{};
    }
    std::vector<FuncDecl> kept;
    std::vector<FuncDecl> taken;
    for (const FuncDecl& method : impl->methods) (constGenericApplication(method) ? taken : kept).push_back(method);
    if (taken.empty()) return item;
    bool open = opensTraitApplication(*impl, taken[0]);
    constGenericImpls.push_back(edit<TopLevelImpl>(arena, item, [&](TopLevelImpl& c) {
        c.methods = std::move(taken);
        c.continues = c.traitName && !open;
    }));
    if (kept.empty() && (!impl->traitName || open)) return TopLevel{};
    return edit<TopLevelImpl>(arena, item, [&](TopLevelImpl& c) { c.methods = std::move(kept); });
}

/** Whether the spec's arguments name a parameter of [member]: `impl Arithmetic<Vec<Int, N>> for Int { oper*<N: Int> … }`. */
bool MonoContext::opensTraitApplication(const TopLevelImpl& impl, const FuncDecl& member) {
    for (const TypeRef& arg : impl.traitArgs) {
        const TypeRefNamed* application = as<TypeRefNamed>(arg);
        if (!application) continue;
        for (const TypeRef& given : application->args) {
            const TypeRefNamed* n = as<TypeRefNamed>(given);
            if (n && n->args.empty() && member.constParams.contains(n->name)) return true;
        }
    }
    return false;
}

std::optional<std::string> MonoContext::closedTraitApplication(const TopLevelImpl& impl) {
    for (const TypeRef& arg : impl.traitArgs) {
        const TypeRefNamed* n = as<TypeRefNamed>(arg);
        TopLevelPack* const* tpl = n && !n->args.empty() ? packTemplates.get(n->name) : nullptr;
        if (!tpl) continue;
        std::vector<TypeRef> args = resolveVariantArguments(**tpl, specializer.withDefaults(**tpl, n->args));
        if (specializer.keyForRefs(**tpl, args)) return MonoNames::mangle(n->name, args);
    }
    return std::nullopt;
}

std::string MonoContext::conformanceKey(const TopLevelImpl& impl, const std::string& specialization) {
    return impl.typeName + " " + impl.traitName.value_or("") + " " + specialization;
}

std::vector<TopLevelImpl*> MonoContext::expandAwaitingImpls() {
    std::vector<TopLevelImpl*> ready;
    std::vector<TopLevelImpl*> waiting;
    for (TopLevelImpl* impl : awaitingSpecialization) {
        std::string specialization = *closedTraitApplication(*impl);
        // Written by an earlier run, for the specialization that run made.
        if (writtenConformances.count(conformanceKey(*impl, specialization))) continue;
        bool exists = packArguments.contains(specialization) || plainPackFields.contains(specialization);
        (exists ? ready : waiting).push_back(impl);
    }
    awaitingSpecialization = std::move(waiting);
    std::vector<TopLevelImpl*> out;
    for (TopLevelImpl* impl : ready) out.push_back(as<TopLevelImpl>(rewriteTopLevel(TopLevel(impl))));
    return out;
}

TypeRefNamed* MonoContext::constGenericApplication(const FuncDecl& method) {
    if (method.constParams.empty()) return nullptr;
    for (TypeRefNamed* candidate : signatureApplications(method)) {
        if (!packTemplates.contains(candidate->name)) continue;
        for (const TypeRef& arg : candidate->args) {
            const TypeRefNamed* n = as<TypeRefNamed>(arg);
            if (n && method.constParams.contains(n->name)) return candidate;
        }
    }
    return nullptr;
}

std::vector<TopLevelImpl*> MonoContext::expandConstGenericMembers() {
    std::vector<TopLevelImpl*> out;
    // With no specialization to bind it, a member is not emitted at all.
    Specializations pending = unseenSpecializations(constGenericMembersOf);
    if (pending.empty()) return out;
    for (const TopLevelImpl* impl : constGenericImpls) {
        // `impl Arithmetic<Vec<Int, N>> for Int` is one implementation for each `N`; any other has one, and its members follow it.
        bool open = opensTraitApplication(*impl, impl->methods[0]);
        OrderedMap<std::string, size_t> writtenFor;
        std::vector<TopLevelImpl> made;
        for (const FuncDecl& method : impl->methods) {
            const TypeRefNamed& application = *constGenericApplication(method);
            const TopLevelPack& tpl = **packTemplates.get(application.name);
            for (const auto& [mangled, concrete] : pending) {
                if (!MonoNames::madeFrom(mangled, application.name)) continue;
                std::optional<TypeMap> bound = matchApplication(method, application, tpl, concrete);
                if (!bound) continue;
                bound->set(application.name, named(arena, mangled));
                std::string key = open ? mangled : "";
                if (!writtenFor.contains(key)) {
                    writtenFor.set(key, made.size());
                    made.push_back(*impl);
                    made.back().methods.clear();
                    if (open) {
                        for (TypeRef& arg : made.back().traitArgs) arg = rewriteType(substituteParams(arg, *bound));
                    }
                }
                made[*writtenFor.get(key)].methods.push_back(specializeConstGenericMember(method, *bound, mangled));
            }
        }
        for (TopLevelImpl& written : made) out.push_back(make(arena, std::move(written)));
    }
    return out;
}

Specializations MonoContext::unseenSpecializations(std::unordered_set<std::string>& seen) {
    Specializations unseen;
    for (const auto& [mangled, arguments] : packArguments) {
        if (seen.insert(mangled).second) unseen.emplace_back(mangled, arguments);
    }
    return unseen;
}

std::vector<TypeRefNamed*> MonoContext::signatureApplications(const FuncDecl& method) {
    std::vector<TypeRefNamed*> found;
    std::function<void(const TypeRef&)> visit = [&](const TypeRef& ref) {
        switch (ref.kind()) {
            case TypeRefKind::Named: {
                TypeRefNamed* n = as<TypeRefNamed>(ref);
                if (!n->args.empty()) found.push_back(n);
                for (const TypeRef& arg : n->args) visit(arg);
                break;
            }
            case TypeRefKind::Reference: visit(cast<TypeRefReference>(ref).inner); break;
            case TypeRefKind::Pointer: visit(cast<TypeRefPointer>(ref).inner); break;
            case TypeRefKind::Nullable: visit(cast<TypeRefNullable>(ref).inner); break;
            case TypeRefKind::Failable: visit(cast<TypeRefFailable>(ref).ok); break;
            case TypeRefKind::Array: visit(cast<TypeRefArray>(ref).element); break;
            default: break;
        }
    };
    for (const Param& p : method.params) visit(p.type);
    if (method.returnType.isExplicit()) visit(method.returnType.ref);
    return found;
}

std::optional<TypeMap> MonoContext::matchApplication(const FuncDecl& method, const TypeRefNamed& application, const TopLevelPack& tpl,
                                                     const std::vector<TypeRef>& concrete) {
    if (application.args.size() != concrete.size()) return std::nullopt;
    TypeMap bound;
    for (size_t index = 0; index < application.args.size(); index++) {
        const TypeRef& argument = application.args[index];
        const TypeRef& actual = concrete[index];
        const TypeRefNamed* n = as<TypeRefNamed>(argument);
        // Only a parameter the member declares stands for whatever is there; any other name is that type.
        bool parameter = n && n->args.empty() && (contains(method.typeParams, n->name) || method.constParams.contains(n->name));
        if (parameter && tpl.constParams.contains(n->name)) continue;
        if (parameter) {
            const TypeRef* existing = bound.get(n->name);
            if (!existing || sameTypeRef(*existing, actual)) {
                bound.set(n->name, actual);
                continue;
            }
        }
        const TypeRefConst* number = as<TypeRefConst>(argument);
        const TypeRefConst* given = as<TypeRefConst>(actual);
        if (number && given ? number->value != given->value : toString(rewriteType(argument)) != toString(actual)) return std::nullopt;
    }
    // A const parameter of the *member* takes its value from the same position.
    for (size_t index = 0; index < tpl.typeParams.size(); index++) {
        if (!tpl.constParams.contains(tpl.typeParams[index])) continue;
        if (index >= application.args.size()) continue;
        const TypeRefNamed* argument = as<TypeRefNamed>(application.args[index]);
        if (!argument) continue;
        if (argument->args.empty()) bound.set(argument->name, concrete[index]);
    }
    return bound;
}

FuncDecl MonoContext::specializeConstGenericMember(const FuncDecl& method, const TypeMap& bound, const std::string& mangled) {
    constBindings = constsOf(bound);
    typeBindings = bound;
    Finally reset{[&] {
        constBindings = {};
        typeBindings = {};
    }};
    FuncDecl copy = method;
    copy.params = mapParamTypes(method.params, [&](const TypeRef& t) { return substituteParams(t, bound); });
    copy.returnType = substituteParams(method.returnType, bound);
    copy.typeParams.clear();
    for (const std::string& p : method.typeParams) {
        if (!bound.contains(p)) copy.typeParams.push_back(p);
    }
    copy.constParams = {};
    for (const std::string& p : method.constParams) {
        if (!bound.contains(p)) copy.constParams.add(p);
    }
    std::vector<PackField> fields;
    if (TopLevelPack* const* pack = packs.get(mangled)) fields = (*pack)->fields;
    copy.body = expandReflectedFields(method.body, fields);
    // Operand-keyed, so the copies coexist on the same receiver.
    return rekeyOperator(rewriteFuncDecl(copy, mangled));
}

FuncDecl MonoContext::rekeyOperator(const FuncDecl& method) {
    if (!Operators::isMember(method.name) || !contains(method.name, '@')) return method;
    if (method.params.size() != 1) return method;
    std::optional<std::string> key = operandKey(method.params[0].type);
    if (!key) return method;
    FuncDecl copy = method;
    copy.name = substringBefore(method.name, "@") + "@" + *key;
    return copy;
}

void MonoContext::rekeyCast(TopLevelImpl& impl) {
    std::optional<std::string> key = impl.traitArgs.empty() ? std::nullopt : operandKey(impl.traitArgs[0]);
    if (!key) return;
    for (FuncDecl& method : impl.methods) {
        if (startsWith(method.name, "oper as") && contains(method.name, '@')) method.name = substringBefore(method.name, "@") + "@" + *key;
    }
}

std::optional<std::string> MonoContext::operandKey(const TypeRef& type) {
    switch (type.kind()) {
        case TypeRefKind::Named: return cast<TypeRefNamed>(type).name;
        case TypeRefKind::Reference: return operandKey(cast<TypeRefReference>(type).inner);
        case TypeRefKind::Pointer: return operandKey(cast<TypeRefPointer>(type).inner);
        case TypeRefKind::Nullable: return operandKey(cast<TypeRefNullable>(type).inner);
        default: return std::nullopt;
    }
}

// ---------------------------------------------------------------------------
// Static members
// ---------------------------------------------------------------------------

std::optional<std::string> MonoContext::staticMemberOwner(const TopLevel& item) {
    const std::string* name = nullptr;
    switch (item.kind()) {
        case TopLevelKind::Func: name = &cast<TopLevelFunc>(item).decl.name; break;
        case TopLevelKind::FinDecl: name = &cast<TopLevelFinDecl>(item).name; break;
        case TopLevelKind::VarDecl: name = &cast<TopLevelVarDecl>(item).name; break;
        case TopLevelKind::LetDecl: name = &cast<TopLevelLetDecl>(item).name; break;
        default: return std::nullopt;
    }
    for (const auto& [owner, _] : packTemplates) {
        if (startsWith(*name, owner + "__")) return owner;
    }
    return std::nullopt;
}

bool MonoContext::isStaticTemplateMember(const TopLevel& item) { return staticMemberOwner(item).has_value(); }

TopLevel MonoContext::renameStaticMember(const TopLevel& item, const std::string& owner, const std::string& mangled) {
    auto rename = [&](const std::string& name) { return mangled + removePrefix(name, owner); };
    switch (item.kind()) {
        case TopLevelKind::Func: return edit<TopLevelFunc>(arena, item, [&](TopLevelFunc& c) { c.decl.name = rename(c.decl.name); });
        case TopLevelKind::FinDecl: return edit<TopLevelFinDecl>(arena, item, [&](TopLevelFinDecl& c) { c.name = rename(c.name); });
        case TopLevelKind::VarDecl: return edit<TopLevelVarDecl>(arena, item, [&](TopLevelVarDecl& c) { c.name = rename(c.name); });
        case TopLevelKind::LetDecl: return edit<TopLevelLetDecl>(arena, item, [&](TopLevelLetDecl& c) { c.name = rename(c.name); });
        default: return item;
    }
}

std::vector<TopLevel> MonoContext::expandStaticMembers(const std::vector<TopLevel>& templates) {
    std::vector<TopLevel> out;
    Specializations pending = unseenSpecializations(staticMembersOf);
    for (const TopLevel& tpl : templates) {
        std::optional<std::string> owner = staticMemberOwner(tpl);
        if (!owner) continue;
        TopLevelPack* const* found = packTemplates.get(*owner);
        if (!found) continue;
        const TopLevelPack& declaration = **found;
        for (const auto& [mangled, arguments] : pending) {
            if (!MonoNames::madeFrom(mangled, *owner)) continue;
            TypeMap bound = zipToMap(declaration.typeParams, arguments);
            // A variadic parameter stands for *all* the remaining arguments.
            typePackBindings = tailPack(declaration.typeParams, arguments);
            TopLevel copy = renameStaticMember(substituteStaticMember(tpl, bound), *owner, mangled);
            constBindings = constsOf(bound);
            typeBindings = bound;
            // Inside a copy, the template's static names mean this specialization's members.
            std::optional<std::string> previousAlias;
            if (const std::string* previous = staticAliases.get(*owner)) previousAlias = *previous;
            staticAliases.set(*owner, mangled);
            TopLevel rewritten;
            {
                Finally reset{[&] {
                    constBindings = {};
                    typeBindings = {};
                    typePackBindings = {};
                    if (!previousAlias) {
                        staticAliases.remove(*owner);
                    } else {
                        staticAliases.set(*owner, *previousAlias);
                    }
                }};
                rewritten = rewriteTopLevel(copy);
            }
            if (rewritten) out.push_back(rewritten);
        }
    }
    return out;
}

TopLevel MonoContext::substituteStaticMember(const TopLevel& item, const TypeMap& bound) {
    auto type = [&](const TypeRef& t) { return t ? substituteParams(t, bound) : t; };
    switch (item.kind()) {
        case TopLevelKind::Func:
            return edit<TopLevelFunc>(arena, item, [&](TopLevelFunc& c) {
                c.decl.params = mapParamTypes(c.decl.params, [&](const TypeRef& t) { return substituteParams(t, bound); });
                c.decl.returnType = substituteParams(c.decl.returnType, bound);
                std::vector<std::string> typeParams;
                for (const std::string& p : c.decl.typeParams) {
                    if (!bound.contains(p)) typeParams.push_back(p);
                }
                c.decl.typeParams = std::move(typeParams);
            });
        case TopLevelKind::FinDecl: return edit<TopLevelFinDecl>(arena, item, [&](TopLevelFinDecl& c) { c.type = type(c.type); });
        case TopLevelKind::VarDecl: return edit<TopLevelVarDecl>(arena, item, [&](TopLevelVarDecl& c) { c.type = type(c.type); });
        case TopLevelKind::LetDecl: return edit<TopLevelLetDecl>(arena, item, [&](TopLevelLetDecl& c) { c.type = type(c.type); });
        default: return item;
    }
}

// ---------------------------------------------------------------------------
// Impls
// ---------------------------------------------------------------------------

std::vector<TopLevelImpl*> MonoContext::expandImpls() {
    // A snapshot at a time: expanding a member can specialize something new.
    std::vector<TopLevelImpl*> expanded;
    while (true) {
        Specializations pending = unseenSpecializations(implsOf);
        if (pending.empty()) return expanded;
        for (const auto& [mangled, arguments] : pending) {
            for (TopLevelImpl* impl : expandImplsOf(mangled, arguments)) expanded.push_back(impl);
        }
    }
}

std::optional<std::string> MonoContext::templateOf(const std::string& mangled) {
    for (const auto& [name, _] : packTemplates) {
        if (MonoNames::madeFrom(mangled, name)) return name;
    }
    return std::nullopt;
}

std::vector<std::string> MonoContext::targetParams(const TopLevelImpl& impl, const TopLevelPack* packTemplate) {
    if (!packTemplate) return {};
    const std::vector<std::string>& declared = packTemplate->typeParams;
    return impl.typeParams.size() == declared.size() ? impl.typeParams : declared;
}

TypeRefNamed* MonoContext::openTraitApplication(const TopLevelImpl& impl) {
    TopLevelPack* const* target = packTemplates.get(impl.typeName);
    if (!target) return nullptr;
    std::vector<std::string> bound = targetParams(impl, *target);
    for (const TypeRef& arg : impl.traitArgs) {
        TypeRefNamed* application = as<TypeRefNamed>(arg);
        if (!application || !packTemplates.contains(application->name)) continue;
        for (const TypeRef& written : application->args) {
            const TypeRefNamed* n = as<TypeRefNamed>(written);
            if (n && n->args.empty() && !contains(bound, n->name) && !declaredTypes.contains(n->name) && !IrTypes::isPrimitiveName(n->name)) {
                return application;
            }
        }
    }
    return nullptr;
}

std::vector<TopLevelImpl*> MonoContext::expandOpenTraitImpls() {
    std::vector<TopLevelImpl*> out;
    // A snapshot: a member written for a pair may specialize something new, which the next round reaches.
    Specializations known;
    for (const auto& [mangled, arguments] : packArguments) known.emplace_back(mangled, arguments);
    for (const auto& [templateName, impls] : implTemplates) {
        const TopLevelPack& target = **packTemplates.get(templateName);
        for (TopLevelImpl* impl : impls) {
            const TypeRefNamed* application = openTraitApplication(*impl);
            if (!application) continue;
            for (const auto& [owner, arguments] : known) {
                TopLevelPack* const* pack = packs.get(owner);
                if (!pack || templateOf(owner) != templateName) continue;
                TypeMap head = zipToMap(targetParams(*impl, &target), arguments);
                for (const auto& [answer, answerArguments] : known) {
                    if (templateOf(answer) != application->name) continue;
                    if (application->args.size() != answerArguments.size()) continue;
                    TypeMap open;
                    bool matches = true;
                    for (size_t i = 0; i < answerArguments.size() && matches; i++) {
                        const TypeRefNamed* n = as<TypeRefNamed>(application->args[i]);
                        const TypeRef* stated = n && n->args.empty() ? head.get(n->name) : nullptr;
                        if (!stated && n && n->args.empty()) stated = open.get(n->name);
                        if (stated) {
                            matches = sameTypeRef(*stated, answerArguments[i]);
                        } else if (n && n->args.empty() && !declaredTypes.contains(n->name) && !IrTypes::isPrimitiveName(n->name)) {
                            open.set(n->name, answerArguments[i]);
                        } else {
                            matches = toString(rewriteType(application->args[i])) == toString(answerArguments[i]);
                        }
                    }
                    if (!matches || !openTraitImplsOf.insert(str((long long)(intptr_t)impl) + " " + owner + " " + answer).second) continue;
                    for (TopLevelImpl* made :
                         specializeImpls(templateName, owner, named(arena, owner), (*pack)->fields, arguments, &target, {impl}, open)) {
                        out.push_back(made);
                    }
                }
            }
        }
    }
    return out;
}

std::vector<TopLevelImpl*> MonoContext::expandImplsOf(const std::string& mangled, const std::vector<TypeRef>& arguments) {
    std::optional<std::string> templateName = templateOf(mangled);
    if (!templateName) return {};
    TopLevelPack* const* found = packs.get(mangled);
    if (!found) return {};
    TopLevelPack* pack = *found;
    std::vector<TopLevelImpl*> templates;
    if (const std::vector<TopLevelImpl*>* impls = implTemplates.get(*templateName)) {
        // `impl Cast<Vec<T, N>> for Vec<U, N>` is written once per pair instead.
        for (TopLevelImpl* impl : *impls) {
            if (!openTraitApplication(*impl)) templates.push_back(impl);
        }
    }
    return specializeImpls(*templateName, mangled, named(arena, mangled), pack->fields, arguments, *packTemplates.get(*templateName),
                           templates);
}

std::vector<TopLevelImpl*> MonoContext::specializeImpls(const std::string& templateName, const std::string& owner,
                                                        const TypeRef& selfType, const std::vector<PackField>& fields,
                                                        const std::vector<TypeRef>& arguments, const TopLevelPack* packTemplate,
                                                        const std::vector<TopLevelImpl*>& templates, const TypeMap& open) {
    const std::string& mangled = owner;
    std::vector<TopLevelImpl*> out;
    for (TopLevelImpl* tpl : templates) {
        // The target's parameters, as this implementation names them.
        std::vector<std::string> packParams = targetParams(*tpl, packTemplate);
        // The specialization binds the pack's parameters, its own name and `Self`; [open] binds
        // the parameters only the spec's arguments name.
        TypeMap argumentBindings = plus(zipToMap(packParams, arguments), open);
        argumentBindings.set(templateName, selfType);
        argumentBindings.set("Self", selfType);
        // A member's own `where` narrows which specializations have it.
        ConstraintEvaluator::Bindings constraintBindings = ConstraintEvaluator::bindingsFor(
            arena, packParams, packTemplate ? packTemplate->variadicParam : std::nullopt, arguments);
        for (const auto& [name, type] : open) {
            for (const auto& [_, binding] : ConstraintEvaluator::bindingsFor(arena, {name}, std::nullopt, {type})) constraintBindings.set(name, binding);
        }
        std::vector<const FuncDecl*> kept;
        for (const FuncDecl& method : tpl->methods) {
            if (ConstraintEvaluator::evaluate(arena, method.whereClause, constraintBindings, conformances).kind !=
                ConstraintEvaluator::Outcome::Kind::Violated) {
                kept.push_back(&method);
            }
        }
        std::vector<FuncDecl> methods;
        for (const FuncDecl* method : kept) {
            // `oper*<K: Int>` on the pack itself is written once per specialization that gives `K` a value.
            bool open = packTemplate && constGenericApplication(*method);
            for (const std::string& p : method->constParams) open = open && !argumentBindings.contains(p);
            if (open) {
                openMembers.push_back({tpl, method, packTemplate, mangled, selfType, fields, arguments, argumentBindings, {}});
                continue;
            }
            methods.push_back(specializeMember(*tpl, *method, packTemplate, mangled, selfType, fields, arguments, argumentBindings));
        }
        TopLevelImpl copy = *tpl;
        copy.typeName = mangled;
        copy.methods = std::move(methods);
        copy.traitArgs.clear();
        for (const TypeRef& arg : tpl->traitArgs) {
            copy.traitArgs.push_back(rewriteType(substituteParams(substituteSelf(arg, selfType), argumentBindings)));
        }
        rekeyCast(copy);
        copy.typeParams = {};
        copy.variadicParam = std::nullopt;
        out.push_back(make(arena, std::move(copy)));
    }
    return out;
}

FuncDecl MonoContext::specializeMember(const TopLevelImpl& tpl, const FuncDecl& method, const TopLevelPack* packTemplate,
                                       const std::string& mangled, const TypeRef& selfType, const std::vector<PackField>& fields,
                                       const std::vector<TypeRef>& arguments, const TypeMap& argumentBindings) {
    std::vector<std::string> packParams = targetParams(tpl, packTemplate);
    // A member's own type parameters shadow the pack's - only the ones it really declares and nothing gave a value to.
    std::unordered_set<std::string> ownTypeParams(method.typeParams.begin(), method.typeParams.end());
    for (const std::string& p : tpl.typeParams) ownTypeParams.erase(p);
    for (const std::string& p : packParams) ownTypeParams.erase(p);
    for (const std::string& p : method.constParams) ownTypeParams.erase(p);
    TypeMap bound;
    for (const auto& [name, ref] : argumentBindings) {
        if (!ownTypeParams.count(name)) bound.set(name, ref);
    }
    for (const auto& [name, ref] : tpl.assocBindings) bound.set(name, ref);
    constBindings = constsOf(argumentBindings);
    typeBindings = bound;
    typePackBindings = packTemplate ? tailPack(packParams, arguments) : OrderedMap<std::string, std::vector<TypeRef>>{};
    FuncDecl specialized = method;
    specialized.params =
        mapParamTypes(method.params, [&](const TypeRef& t) { return substituteParams(substituteSelf(t, selfType), bound); });
    specialized.returnType = substituteParams(substituteSelf(method.returnType, selfType), bound);
    specialized.body = expandReflectedFields(method.body, fields);
    specialized.typeParams.clear();
    for (const std::string& p : method.typeParams) {
        if ((tpl.variadicParam && p == *tpl.variadicParam) || argumentBindings.contains(p)) continue;
        specialized.typeParams.push_back(p);
    }
    specialized.constParams = {};
    for (const std::string& p : method.constParams) {
        if (!argumentBindings.contains(p)) specialized.constParams.add(p);
    }
    if (method.variadicParam && tpl.variadicParam && *method.variadicParam == *tpl.variadicParam) {
        specialized.variadicParam = std::nullopt;
    }
    Finally reset{[&] {
        constBindings = {};
        typeBindings = {};
    }};
    return rekeyOperator(rewriteFuncDecl(specialized, mangled));
}

std::vector<TopLevelImpl*> MonoContext::expandOpenMembers() {
    std::vector<TopLevelImpl*> out;
    // A snapshot: a member written for one specialization may make another, which the next round reaches.
    Specializations known;
    for (const auto& [mangled, arguments] : packArguments) known.emplace_back(mangled, arguments);
    for (OpenMember& member : openMembers) {
        // The application with everything the owner decides already in it: `Mat<T, C, K, O>` of a `Mat<Float, 2, 3>` is `Mat<Float, 3, K, …>`.
        TypeRefNamed application = *constGenericApplication(*member.method);
        for (TypeRef& arg : application.args) arg = substituteParams(arg, member.bindings);
        const TopLevelPack& tpl = **packTemplates.get(application.name);
        std::vector<FuncDecl> methods;
        for (const auto& [mangled, concrete] : known) {
            if (templateOf(mangled) != application.name || !member.seen.insert(mangled).second) continue;
            std::optional<TypeMap> own = matchApplication(*member.method, application, tpl, concrete);
            if (!own) continue;
            TypeMap bindings = plus(member.bindings, *own);
            ConstraintEvaluator::Bindings values;
            for (const auto& [name, type] : bindings) {
                if (std::optional<ConstraintEvaluator::Binding> value = ConstraintEvaluator::bindingOf(arena, type)) values.set(name, *value);
            }
            if (ConstraintEvaluator::evaluate(arena, member.method->whereClause, values, conformances).kind ==
                ConstraintEvaluator::Outcome::Kind::Violated) {
                continue;
            }
            methods.push_back(specializeMember(*member.impl, *member.method, member.packTemplate, member.owner, member.selfType,
                                               member.fields, member.arguments, bindings));
        }
        if (methods.empty()) continue;
        TopLevelImpl copy = *member.impl;
        copy.typeName = member.owner;
        copy.methods = std::move(methods);
        copy.typeParams = {};
        copy.variadicParam = std::nullopt;
        copy.continues = copy.traitName.has_value();
        out.push_back(make(arena, std::move(copy)));
    }
    return out;
}

TypeAnnotation MonoContext::substituteSelf(const TypeAnnotation& annotation, const TypeRef& selfType) {
    return annotation.isExplicit() ? explicitType(substituteSelf(annotation.ref, selfType)) : annotation;
}

TypeRef MonoContext::substituteSelf(const TypeRef& type, const TypeRef& selfType) {
    if (const TypeRefNamed* n = as<TypeRefNamed>(type)) {
        if (n->name == "Self" && n->args.empty()) return selfType;
        std::vector<TypeRef> args;
        for (const TypeRef& arg : n->args) args.push_back(substituteSelf(arg, selfType));
        return edit<TypeRefNamed>(arena, type, [&](TypeRefNamed& c) { c.args = std::move(args); });
    }
    return mapChildren(
        arena, type, [&](const TypeRef& t) { return substituteSelf(t, selfType); }, asWritten, true);
}

// ---------------------------------------------------------------------------
// Reflected fields
// ---------------------------------------------------------------------------

bool MonoContext::reflectedSelfFields(const Expr& expr) { return reflectedFieldsOf(expr) != nullptr; }

ExprCall* MonoContext::reflectedFieldsOf(const Expr& expr) {
    const ExprMember* member = as<ExprMember>(expr);
    if (!member || member->name != "fields") return nullptr;
    Expr target = is<ExprGrouping>(member->target) ? cast<ExprGrouping>(member->target).expr : member->target;
    ExprCall* call = as<ExprCall>(target);
    if (!call || call->callee != "__reflect") return nullptr;
    const ExprIdentifier* id = call->args.size() == 1 ? as<ExprIdentifier>(call->args[0]) : nullptr;
    if (!id) return nullptr;
    const std::string& name = id->name;
    return (name == "Self" || packTemplates.contains(name) || plainPackFields.contains(name)) ? call : nullptr;
}

std::vector<PackField> MonoContext::reflectedFields(const Expr& expr, const std::vector<PackField>& fallback) {
    ExprCall* call = reflectedFieldsOf(expr);
    if (!call) return fallback;
    const ExprIdentifier* id = call->args.size() == 1 ? as<ExprIdentifier>(call->args[0]) : nullptr;
    if (!id) return fallback;
    if (id->name == "Self") return fallback;
    TopLevelPack* const* found = packTemplates.get(id->name);
    if (!found) {
        if (const std::vector<PackField>* plain = plainPackFields.get(id->name)) return *plain;
        return fallback;
    }
    const TopLevelPack& tpl = **found;
    std::vector<TypeRef> arguments;
    for (const TypeRef& arg : call->typeArgs) arguments.push_back(substituteParams(arg, typeBindings));
    ConstraintEvaluator::Bindings bound;
    size_t n = std::min(tpl.typeParams.size(), arguments.size());
    for (size_t i = 0; i < n; i++) {
        if (std::optional<ConstraintEvaluator::Binding> binding = ConstraintEvaluator::bindingOf(arena, arguments[i])) {
            bound.set(tpl.typeParams[i], *binding);
        }
    }
    std::vector<PackField> out;
    for (const PackField& f : tpl.fields) {
        if (ConstraintEvaluator::evaluate(arena, f.condition, bound, nullptr).kind != ConstraintEvaluator::Outcome::Kind::Violated) {
            out.push_back(f);
        }
    }
    return out;
}

std::vector<Stmt> MonoContext::expandReflectedFields(const std::vector<Stmt>& body, std::vector<PackField> fields) {
    currentFields = fields;
    return expandReflectedFieldsInner(body, fields);
}

std::vector<Stmt> MonoContext::expandReflectedFieldsInner(const std::vector<Stmt>& body, const std::vector<PackField>& fields) {
    std::vector<Stmt> out;
    for (const Stmt& stmt : body) {
        const StmtInlineFor* loop = as<StmtInlineFor>(stmt);
        if (!loop || !reflectedSelfFields(loop->iterable)) {
            append(out, expandReflectedStmt(stmt, fields, nullptr));
            continue;
        }
        std::vector<PackField> reflected = reflectedFields(loop->iterable, fields);
        for (size_t index = 0; index < reflected.size(); index++) {
            FieldBinding binding{loop->name, loop->indexName, (int32_t)index, reflected[index]};
            std::vector<Stmt> iteration;
            for (const Stmt& s : loop->body) append(iteration, expandReflectedStmt(s, fields, &binding));
            // Each iteration is its own scope, as a runtime loop body would be.
            bool declares = std::any_of(iteration.begin(), iteration.end(), [](const Stmt& s) {
                return is<StmtFinDecl>(s) || is<StmtVarDecl>(s) || is<StmtLetDecl>(s);
            });
            if (declares) {
                StmtScope scope;
                scope.body = std::move(iteration);
                scope.line = loop->line;
                scope.column = loop->column;
                out.push_back(make(arena, std::move(scope)));
            } else {
                append(out, iteration);
            }
        }
    }
    return out;
}

std::vector<Stmt> MonoContext::expandReflectedStmt(const Stmt& stmt, const std::vector<PackField>& fields, const FieldBinding* binding) {
    auto expr = [&](const Expr& value) { return substituteReflectedExpr(value, binding); };
    auto optional = [&](const Expr& value) { return value ? expr(value) : value; };
    auto exprs = [&](const std::vector<Expr>& values) {
        std::vector<Expr> out;
        out.reserve(values.size());
        for (const Expr& v : values) out.push_back(expr(v));
        return out;
    };
    auto nested = [&](const std::vector<Stmt>& items) {
        std::vector<Stmt> out;
        for (const Stmt& s : items) append(out, expandReflectedStmt(s, fields, binding));
        return out;
    };
    auto nestedOpt = [&](const std::optional<std::vector<Stmt>>& items) {
        return items ? std::optional<std::vector<Stmt>>(nested(*items)) : std::nullopt;
    };
    auto declaration = [&](auto& c) {
        TypeRef self = named(arena, "Self");
        c.type = substituteSelf(c.type, self);
        c.initializer = expr(c.initializer);
    };
    auto initializer = [&](auto& c) { c.initializer = expr(c.initializer); };
    auto branch = [&](auto& c) {
        c.condition = expr(c.condition);
        c.thenBranch = nested(c.thenBranch);
        c.elseBranch = nestedOpt(c.elseBranch);
    };
    Stmt rewritten;
    switch (stmt.kind()) {
        case StmtKind::Import: rewritten = stmt; break;
        case StmtKind::VarDecl: rewritten = edit<StmtVarDecl>(arena, stmt, declaration); break;
        case StmtKind::FinDecl: rewritten = edit<StmtFinDecl>(arena, stmt, declaration); break;
        case StmtKind::LetDecl: rewritten = edit<StmtLetDecl>(arena, stmt, declaration); break;
        case StmtKind::InlineVar: rewritten = edit<StmtInlineVar>(arena, stmt, initializer); break;
        case StmtKind::InlineFin: rewritten = edit<StmtInlineFin>(arena, stmt, initializer); break;
        case StmtKind::InlineLet: rewritten = edit<StmtInlineLet>(arena, stmt, initializer); break;
        case StmtKind::RemDecl: rewritten = edit<StmtRemDecl>(arena, stmt, initializer); break;
        case StmtKind::Assignment: rewritten = edit<StmtAssignment>(arena, stmt, [&](auto& c) { c.value = expr(c.value); }); break;
        case StmtKind::InlineAssignment:
            rewritten = edit<StmtInlineAssignment>(arena, stmt, [&](auto& c) { c.value = expr(c.value); });
            break;
        case StmtKind::Exchange:
            rewritten = edit<StmtExchange>(arena, stmt, [&](auto& c) {
                c.left = expr(c.left);
                c.right = expr(c.right);
            });
            break;
        case StmtKind::IndexAssign:
            rewritten = edit<StmtIndexAssign>(arena, stmt, [&](auto& c) {
                c.target = expr(c.target);
                c.index = expr(c.index);
                c.value = expr(c.value);
            });
            break;
        case StmtKind::MemberAssign: {
            const StmtMemberAssign& assign = cast<StmtMemberAssign>(stmt);
            std::optional<std::string> folded;
            if (assign.nameExpr && binding) folded = foldFieldNameExpr(assign.nameExpr, *binding);
            rewritten = edit<StmtMemberAssign>(arena, stmt, [&](auto& c) {
                c.target = expr(c.target);
                c.value = expr(c.value);
                c.name = withIndex(c.name, binding);
                if (folded) {
                    c.name = *folded;
                    c.nameExpr = Expr{};
                }
            });
            break;
        }
        case StmtKind::DerefAssign:
            rewritten = edit<StmtDerefAssign>(arena, stmt, [&](auto& c) {
                c.target = expr(c.target);
                c.value = expr(c.value);
            });
            break;
        case StmtKind::Return: rewritten = edit<StmtReturn>(arena, stmt, [&](auto& c) { c.value = optional(c.value); }); break;
        case StmtKind::ExprStmt: rewritten = edit<StmtExprStmt>(arena, stmt, [&](auto& c) { c.expr = expr(c.expr); }); break;
        case StmtKind::Throw: rewritten = edit<StmtThrow>(arena, stmt, [&](auto& c) { c.value = expr(c.value); }); break;
        case StmtKind::Panic: rewritten = edit<StmtPanic>(arena, stmt, [&](auto& c) { c.message = expr(c.message); }); break;
        case StmtKind::Yield: rewritten = edit<StmtYield>(arena, stmt, [&](auto& c) { c.value = expr(c.value); }); break;
        case StmtKind::Assert:
            rewritten = edit<StmtAssert>(arena, stmt, [&](auto& c) {
                c.condition = expr(c.condition);
                c.message = expr(c.message);
            });
            break;
        case StmtKind::InlineAssert:
            rewritten = edit<StmtInlineAssert>(arena, stmt, [&](auto& c) {
                c.condition = expr(c.condition);
                c.message = expr(c.message);
            });
            break;
        case StmtKind::Trace:
            rewritten = edit<StmtTrace>(arena, stmt, [&](auto& c) {
                c.message = expr(c.message);
                c.level = optional(c.level);
            });
            break;
        case StmtKind::InlineTrace:
            rewritten = edit<StmtInlineTrace>(arena, stmt, [&](auto& c) {
                c.message = expr(c.message);
                c.level = optional(c.level);
            });
            break;
        case StmtKind::If: rewritten = edit<StmtIf>(arena, stmt, branch); break;
        case StmtKind::InlineIf: rewritten = edit<StmtInlineIf>(arena, stmt, branch); break;
        case StmtKind::DeepInlineIf: rewritten = edit<StmtDeepInlineIf>(arena, stmt, branch); break;
        case StmtKind::While:
            rewritten = edit<StmtWhile>(arena, stmt, [&](auto& c) {
                c.condition = expr(c.condition);
                c.body = nested(c.body);
            });
            break;
        case StmtKind::For:
            rewritten = edit<StmtFor>(arena, stmt, [&](auto& c) {
                c.iterable = expr(c.iterable);
                c.step = optional(c.step);
                c.body = nested(c.body);
            });
            break;
        case StmtKind::InlineFor: {
            if (reflectedSelfFields(cast<StmtInlineFor>(stmt).iterable)) {
                std::vector<Stmt> written = expandReflectedFields({stmt}, fields);
                // What the loop inside wrote may still name this loop's field.
                return binding ? nested(written) : written;
            }
            rewritten = edit<StmtInlineFor>(arena, stmt, [&](auto& c) {
                c.iterable = expr(c.iterable);
                c.body = nested(c.body);
            });
            break;
        }
        case StmtKind::Loop:
            rewritten = edit<StmtLoop>(arena, stmt, [&](auto& c) {
                c.iterable = optional(c.iterable);
                c.body = nested(c.body);
            });
            break;
        case StmtKind::When:
            rewritten = edit<StmtWhen>(arena, stmt, [&](auto& c) {
                c.scrutinee = expr(c.scrutinee);
                std::vector<WhenBranch> branches;
                for (const WhenBranch& b : c.branches) {
                    WhenBranch copy = b;
                    copy.patterns = exprs(b.patterns);
                    copy.body = nested(b.body);
                    branches.push_back(std::move(copy));
                }
                c.branches = std::move(branches);
                c.elseBranch = nestedOpt(c.elseBranch);
            });
            break;
        case StmtKind::Try:
            rewritten = edit<StmtTry>(arena, stmt, [&](auto& c) {
                c.body = nested(c.body);
                c.catchBody = nestedOpt(c.catchBody);
            });
            break;
        case StmtKind::Defer: rewritten = edit<StmtDefer>(arena, stmt, [&](auto& c) { c.body = nested(c.body); }); break;
        case StmtKind::Scope: rewritten = edit<StmtScope>(arena, stmt, [&](auto& c) { c.body = nested(c.body); }); break;
        case StmtKind::InlineBlock: rewritten = edit<StmtInlineBlock>(arena, stmt, [&](auto& c) { c.body = nested(c.body); }); break;
        case StmtKind::DeepInlineBlock:
            rewritten = edit<StmtDeepInlineBlock>(arena, stmt, [&](auto& c) { c.body = nested(c.body); });
            break;
        case StmtKind::Effect:
            rewritten = edit<StmtEffect>(arena, stmt, [&](auto& c) {
                if (c.dependencies) c.dependencies = exprs(*c.dependencies);
                c.body = nested(c.body);
            });
            break;
        case StmtKind::UsingContext:
            rewritten = edit<StmtUsingContext>(arena, stmt, [&](auto& c) {
                c.values = exprs(c.values);
                c.body = nested(c.body);
            });
            break;
        case StmtKind::NoInline:
            rewritten = edit<StmtNoInline>(arena, stmt, [&](auto& c) { c.stmt = single(expandReflectedStmt(c.stmt, fields, binding)); });
            break;
        case StmtKind::Break:
            rewritten = edit<StmtBreak>(arena, stmt, [&](auto& c) { c.value = c.value ? rewriteExpr(c.value) : c.value; });
            break;
        case StmtKind::Continue: rewritten = stmt; break;
        default: AZORA_UNREACHABLE();
    }
    return {rewritten};
}

std::optional<std::string> MonoContext::foldFieldNameExpr(const Expr& nameExpr, const FieldBinding& binding) {
    const ExprMember* member = as<ExprMember>(nameExpr);
    if (!member || member->name != "name") return std::nullopt;
    const ExprIdentifier* target = as<ExprIdentifier>(member->target);
    if (!target || target->name != binding.variable) return std::nullopt;
    return binding.field.name;
}

std::string MonoContext::withIndex(const std::string& name, const FieldBinding* binding) {
    return binding && binding->indexName ? replaceAll(name, "$" + *binding->indexName, str(binding->index)) : name;
}

std::vector<Expr> MonoContext::expandArgument(const Expr& arg, const FieldBinding* binding) {
    const ExprInlineForArgs* loop = as<ExprInlineForArgs>(arg);
    if (!loop || !reflectedSelfFields(loop->iterable)) return {substituteReflectedExpr(arg, binding)};
    std::vector<Expr> out;
    std::vector<PackField> reflected = reflectedFields(loop->iterable, currentFields);
    for (size_t index = 0; index < reflected.size(); index++) {
        FieldBinding each{loop->name, std::nullopt, (int32_t)index, reflected[index]};
        // The body may be such a loop itself.
        for (const Expr& argument : expandArgument(substituteReflectedExpr(loop->body, &each), binding)) {
            out.push_back(withArgumentIndex(arena, *loop, index, argument));
        }
    }
    return out;
}

Expr MonoContext::substituteReflectedExpr(const Expr& expr, const FieldBinding* binding) {
    if (binding) {
        if (const ExprIdentifier* id = as<ExprIdentifier>(expr); id && binding->indexName && id->name == *binding->indexName) {
            return make(arena, ExprIntLiteral{(int64_t)binding->index, id->line, id->column, id->length});
        }
        // `self.${f.name}` - a spliced member name folds to the field it names.
        if (const ExprMember* member = as<ExprMember>(expr); member && member->nameExpr) {
            if (std::optional<std::string> folded = foldFieldNameExpr(member->nameExpr, *binding)) {
                Expr target = substituteReflectedExpr(member->target, binding);
                return make(arena, ExprMember{target, *folded, member->line, member->column, member->length});
            }
        }
        // `reflect<f>.hasAnnot<D>` / `reflect<f>.annotMeta<D>.x` - what the field was annotated with.
        if (const ExprCall* call = as<ExprCall>(expr); call && call->callee == "__hasAnnot" && call->args.size() == 1) {
            const ExprIdentifier* arg = as<ExprIdentifier>(call->args[0]);
            if (arg && arg->name == binding->variable) {
                std::optional<std::string> wanted;
                if (call->typeArgs.size() == 1) wanted = displayName(call->typeArgs[0]);
                bool has = wanted && std::any_of(binding->field.annotations.begin(), binding->field.annotations.end(),
                                                 [&](const Annotation& a) { return a.name == *wanted; });
                return make(arena, ExprBoolLiteral{has, call->line, call->column});
            }
        }
        if (const ExprMember* member = as<ExprMember>(expr)) {
            const ExprCall* target = as<ExprCall>(member->target);
            if (target && target->callee == "__annotMeta" && target->args.size() == 1) {
                const ExprIdentifier* arg = as<ExprIdentifier>(target->args[0]);
                if (arg && arg->name == binding->variable) {
                    std::optional<std::string> wanted;
                    if (target->typeArgs.size() == 1) wanted = displayName(target->typeArgs[0]);
                    TopLevelDeco* const* declaration = wanted ? decorators.get(*wanted) : nullptr;
                    if (declaration) {
                        DecoratorMetadata::Applied applied;
                        applied.declaration = *declaration;
                        for (const Annotation& a : binding->field.annotations) {
                            if (a.name == *wanted) {
                                applied.directApplication = a;
                                break;
                            }
                        }
                        if (Expr value = DecoratorMetadata::fieldValue(arena, applied, member->name)) return value;
                    }
                }
            }
        }
        // `f.name` / `f.typeName` - the field's declared name and type, as text.
        if (const ExprMember* member = as<ExprMember>(expr)) {
            const ExprIdentifier* target = as<ExprIdentifier>(member->target);
            if (target && target->name == binding->variable) {
                AzStdlib::requireBridgeProperty("std.reflection.ReflectedField", member->name, member->line);
                if (member->name == "name") return make(arena, ExprStringLiteral{binding->field.name, member->line, member->column});
                if (member->name == "typeName") {
                    return make(arena, ExprStringLiteral{displayName(binding->field.type), member->line, member->column});
                }
            }
            if (target && member->name == "value" && target->name == binding->variable) {
                Expr self = make(arena, ExprIdentifier{"self", member->line, member->column, 4});
                return make(arena, ExprMember{self, binding->field.name, member->line, member->column, member->length});
            }
        }
    }
    auto sub = [&](const Expr& e) { return substituteReflectedExpr(e, binding); };
    auto subAll = [&](const std::vector<Expr>& values) {
        std::vector<Expr> out;
        out.reserve(values.size());
        for (const Expr& v : values) out.push_back(sub(v));
        return out;
    };
    // `Self(inline for f in reflect<Self>.fields { … })` - one argument per field, wherever arguments are written.
    auto arguments = [&](const std::vector<Expr>& written) {
        std::vector<Expr> args;
        for (const Expr& arg : written) {
            for (const Expr& each : expandArgument(arg, binding)) args.push_back(each);
        }
        return args;
    };
    switch (expr.kind()) {
        case ExprKind::Binary:
            return edit<ExprBinary>(arena, expr, [&](auto& c) {
                c.left = sub(c.left);
                c.right = sub(c.right);
            });
        case ExprKind::InCheck:
            return edit<ExprInCheck>(arena, expr, [&](auto& c) {
                c.value = sub(c.value);
                c.collection = sub(c.collection);
            });
        case ExprKind::IncDec: return edit<ExprIncDec>(arena, expr, [&](auto& c) { c.target = sub(c.target); });
        case ExprKind::Call: return edit<ExprCall>(arena, expr, [&](auto& c) { c.args = arguments(c.args); });
        // `.(…)` and `.Case(…)`, whose type the place they are written in names.
        case ExprKind::InferredMember:
            return edit<ExprInferredMember>(arena, expr, [&](auto& c) {
                if (c.ctorArgs) c.ctorArgs = arguments(*c.ctorArgs);
                if (c.scopeCall) {
                    std::vector<Expr> args = arguments(c.scopeCall->args);
                    c.scopeCall = edit<ExprCall>(arena, Expr(c.scopeCall), [&](ExprCall& call) { call.args = std::move(args); });
                }
            });
        case ExprKind::Unary: return edit<ExprUnary>(arena, expr, [&](auto& c) { c.operand = sub(c.operand); });
        case ExprKind::Grouping: return edit<ExprGrouping>(arena, expr, [&](auto& c) { c.expr = sub(c.expr); });
        case ExprKind::Range:
            return edit<ExprRange>(arena, expr, [&](auto& c) {
                c.from = sub(c.from);
                c.to = sub(c.to);
            });
        case ExprKind::ArrayLiteral: return edit<ExprArrayLiteral>(arena, expr, [&](auto& c) { c.elements = arguments(c.elements); });
        case ExprKind::SetLiteral: return edit<ExprSetLiteral>(arena, expr, [&](auto& c) { c.elements = arguments(c.elements); });
        case ExprKind::Index:
            return edit<ExprIndex>(arena, expr, [&](auto& c) {
                c.target = sub(c.target);
                c.index = sub(c.index);
            });
        case ExprKind::Member:
            return edit<ExprMember>(arena, expr, [&](auto& c) {
                c.target = sub(c.target);
                c.name = withIndex(c.name, binding);
            });
        case ExprKind::MethodCall:
            return edit<ExprMethodCall>(arena, expr, [&](auto& c) {
                c.target = sub(c.target);
                c.args = arguments(c.args);
            });
        case ExprKind::StringTemplate:
            return edit<ExprStringTemplate>(arena, expr, [&](auto& c) {
                for (StringTemplatePart& part : c.parts) {
                    if (!part.isLiteral) part = exprPart(sub(part.expr));
                }
            });
        case ExprKind::TupleLit: return edit<ExprTupleLit>(arena, expr, [&](auto& c) { c.elements = subAll(c.elements); });
        case ExprKind::VariantLit: return edit<ExprVariantLit>(arena, expr, [&](auto& c) { c.elements = subAll(c.elements); });
        case ExprKind::TupleAccess: return edit<ExprTupleAccess>(arena, expr, [&](auto& c) { c.target = sub(c.target); });
        case ExprKind::CatchExpr:
            return edit<ExprCatchExpr>(arena, expr, [&](auto& c) {
                c.expr = sub(c.expr);
                c.fallback = sub(c.fallback);
            });
        case ExprKind::TryPropagate: return edit<ExprTryPropagate>(arena, expr, [&](auto& c) { c.expr = sub(c.expr); });
        case ExprKind::IfExpr:
            return edit<ExprIfExpr>(arena, expr, [&](auto& c) {
                c.condition = sub(c.condition);
                c.thenExpr = sub(c.thenExpr);
                c.elseExpr = sub(c.elseExpr);
                if (c.subject) c.subject = sub(c.subject);
                for (Expr& one : c.cases) one = sub(one);
            });
        case ExprKind::Lambda:
            return edit<ExprLambda>(arena, expr, [&](auto& c) {
                std::vector<Stmt> body;
                for (const Stmt& s : c.body) append(body, expandReflectedStmt(s, {}, binding));
                c.body = std::move(body);
            });
        case ExprKind::NamedArg:
            return edit<ExprNamedArg>(arena, expr, [&](auto& c) {
                c.value = sub(c.value);
                c.name = withIndex(c.name, binding);
            });
        case ExprKind::InlineForArgs:
            return edit<ExprInlineForArgs>(arena, expr, [&](auto& c) {
                c.iterable = sub(c.iterable);
                c.body = sub(c.body);
            });
        case ExprKind::NullCoalesce:
            return edit<ExprNullCoalesce>(arena, expr, [&](auto& c) {
                c.left = sub(c.left);
                c.right = sub(c.right);
            });
        case ExprKind::SafeMember: return edit<ExprSafeMember>(arena, expr, [&](auto& c) { c.target = sub(c.target); });
        case ExprKind::Cast: return edit<ExprCast>(arena, expr, [&](auto& c) { c.expr = sub(c.expr); });
        case ExprKind::IsCheck: return edit<ExprIsCheck>(arena, expr, [&](auto& c) { c.expr = sub(c.expr); });
        case ExprKind::MapLit:
            return edit<ExprMapLit>(arena, expr, [&](auto& c) {
                for (auto& entry : c.entries) {
                    Expr key = sub(entry.first);
                    Expr value = sub(entry.second);
                    entry = {key, value};
                }
            });
        case ExprKind::Alloc: return edit<ExprAlloc>(arena, expr, [&](auto& c) { c.value = sub(c.value); });
        case ExprKind::Deref: return edit<ExprDeref>(arena, expr, [&](auto& c) { c.target = sub(c.target); });
        case ExprKind::Isolated: return edit<ExprIsolated>(arena, expr, [&](auto& c) { c.value = sub(c.value); });
        case ExprKind::Await: return edit<ExprAwait>(arena, expr, [&](auto& c) { c.value = sub(c.value); });
        case ExprKind::Spread: return edit<ExprSpread>(arena, expr, [&](auto& c) { c.array = sub(c.array); });
        default: return expr;
    }
}

}  // namespace azora
