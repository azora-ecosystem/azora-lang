// Decorator resolution (see decorator_resolver.h).
#include "semantic/decorator_resolver.h"

#include "base/collections.h"
#include "base/text.h"
#include "frontend/ast_util.h"
#include "frontend/operators.h"
#include "semantic/decorator_metadata.h"

#include <algorithm>
#include <functional>
#include <unordered_map>
#include <unordered_set>

namespace azora {
namespace DecoratorResolver {

namespace {

struct Site {
    std::string identity;
    DecoTarget target = DecoTarget::Pack;
    TypeRef type;
    std::vector<Annotation> annotations;
};

struct GraphValidation {
    std::vector<std::string> errors;
    std::unordered_set<std::string> invalidDecorators;
};

const std::vector<DecoTarget>& allTargets() {
    static const std::vector<DecoTarget> entries = {
        DecoTarget::Pack,        DecoTarget::Func,     DecoTarget::AsyncFunc,  DecoTarget::Prop,       DecoTarget::AsyncProp,
        DecoTarget::Enum,        DecoTarget::VariantEnum, DecoTarget::EnumValue, DecoTarget::Error,     DecoTarget::VariantError,
        DecoTarget::ErrorValue,  DecoTarget::UnsafeUnion, DecoTarget::UnionValue, DecoTarget::Annot,    DecoTarget::Field,
        DecoTarget::Param,       DecoTarget::Var,      DecoTarget::Let,        DecoTarget::Val,        DecoTarget::Fin,
        DecoTarget::Test,        DecoTarget::Module,   DecoTarget::Ctor,       DecoTarget::Dtor,       DecoTarget::TypeAlias,
        DecoTarget::Bridge,      DecoTarget::Oper,
    };
    return entries;
}

bool allows(const OrderedSet<DecoTarget>& targets, DecoTarget target) { return targets.empty() || targets.contains(target); }

bool isIntegerType(const std::string& n) {
    static const std::unordered_set<std::string> names = {"Byte", "UByte", "Short", "UShort", "Cent", "UCent", "Int", "UInt", "Long", "ULong"};
    return names.count(n) != 0;
}
bool isFloatingType(const std::string& n) { return n == "Float" || n == "Double" || n == "Quad"; }

std::string displayIdentity(const std::string& identity) { return replaceAll(identity, ".", "::"); }

TypeRef named(Arena& arena, const std::string& name, std::vector<TypeRef> args = {}) {
    TypeRefNamed n;
    n.name = name;
    n.args = std::move(args);
    return make(arena, std::move(n));
}

struct Resolver {
    Arena& arena;
    const Program& program;
    SymbolTable& table;
    /** Types chosen for `.Name` arguments, by where each was written. */
    std::vector<std::pair<const ExprInferredMember*, std::string>> inferredOwners;

    std::vector<std::string> resolve() {
        GraphValidation graph = validateGraphs();
        std::vector<std::string> errors = graph.errors;
        std::vector<Site> sites = collectSites();
        std::unordered_map<std::string, const Site*> sitesByIdentity;
        for (const Site& s : sites) sitesByIdentity[s.identity] = &s;
        std::unordered_map<std::string, TopLevelDeco*> decoratorDeclarations;
        for (const TopLevel& item : program.items) {
            if (TopLevelDeco* deco = as<TopLevelDeco>(item)) decoratorDeclarations[deco->name] = deco;
        }

        for (const TopLevel& item : program.items) {
            const TopLevelImpl* impl = as<TopLevelImpl>(item);
            if (!impl || !impl->traitName) continue;
            const std::string& name = *impl->traitName;
            const SpecSymbol* contract = table.lookupSpec(name);
            if (!contract || !contract->isDecorator) continue;
            if (!impl->methods.empty()) {
                errors.push_back("line " + str(impl->line) + ": decorator '" + name + "' is a marker contract; its implementation body must be empty");
                continue;
            }
            if (!impl->traitArgs.empty()) {
                errors.push_back("line " + str(impl->line) + ": decorator '" + name + "' does not accept implementation type arguments");
                continue;
            }
            auto declaration = decoratorDeclarations.find(name);
            if (declaration == decoratorDeclarations.end()) continue;
            Annotation application;
            application.name = name;
            application.args = impl->decoratorArgs;
            application.line = impl->line;
            application.column = impl->column;
            application.namedArgs = impl->decoratorNamedArgs;
            if (!validateApplication(application, declaration->second, errors)) continue;
            std::vector<const Site*> targetSites;
            bool wildcard = endsWith(impl->typeName, ".*");
            if (wildcard) {
                std::string owner = removeSuffix(impl->typeName, ".*");
                auto ownerSite = sitesByIdentity.find(owner);
                if (ownerSite == sitesByIdentity.end() || ownerSite->second->target != DecoTarget::Pack) {
                    errors.push_back("line " + str(impl->line) + ": decorator wildcard '" + owner + "::*' requires a declared pack");
                    continue;
                }
                for (const Site& s : sites) {
                    if (s.target == DecoTarget::Field && startsWith(s.identity, owner + ".")) targetSites.push_back(&s);
                }
            } else {
                auto found = sitesByIdentity.find(impl->typeName);
                if (found != sitesByIdentity.end()) targetSites.push_back(found->second);
            }
            if (targetSites.empty() && !wildcard) {
                errors.push_back("line " + str(impl->line) + ": cannot apply decorator '" + name + "' to unknown target '" +
                                 displayIdentity(impl->typeName) + "'");
                continue;
            }
            for (const Site* site : targetSites) applyDecorator(*site, name, impl->line, graph.invalidDecorators, errors);
        }

        for (const Site& site : sites) {
            for (const Annotation& annotation : site.annotations) {
                const SpecSymbol* contract = table.lookupSpec(annotation.name);
                if (!contract || !contract->isDecorator) continue;
                auto declaration = decoratorDeclarations.find(annotation.name);
                if (declaration == decoratorDeclarations.end()) continue;
                if (!validateApplication(annotation, declaration->second, errors)) continue;
                applyDecorator(site, annotation.name, annotation.line, graph.invalidDecorators, errors);
            }
        }
        // Published once every argument has been matched to its field.
        for (const auto& [member, owner] : inferredOwners) table.defineInferredMember(*member, owner);
        return errors;
    }

    bool validateApplication(const Annotation& annotation, TopLevelDeco* declaration, std::vector<std::string>& errors) {
        bool valid = true;
        const std::vector<PackField>& fields = declaration->fields;
        if (annotation.args.size() > fields.size()) {
            errors.push_back("line " + str(annotation.line) + ": decorator '@" + annotation.name + "' expects at most " +
                             str((long long)fields.size()) + " argument(s), got " + str((long long)annotation.args.size()));
            valid = false;
        }
        OrderedSet<std::string> assigned;
        size_t positional = std::min(annotation.args.size(), fields.size());
        for (size_t index = 0; index < positional; index++) {
            const PackField& field = fields[index];
            assigned.add(field.name);
            if (!literalMatches(field.type, annotation.args[index])) {
                errors.push_back("line " + str(annotation.line) + ": decorator field '" + field.name + "' expects " + displayName(field.type));
                valid = false;
            }
        }
        for (const auto& [name, value] : annotation.namedArgs) {
            const PackField* field = nullptr;
            for (const PackField& f : fields) {
                if (f.name == name) {
                    field = &f;
                    break;
                }
            }
            if (!field) {
                errors.push_back("line " + str(annotation.line) + ": decorator '@" + annotation.name + "' has no field '" + name + "'");
                valid = false;
                continue;
            }
            if (!assigned.add(name)) {
                errors.push_back("line " + str(annotation.line) + ": decorator field '" + name + "' is assigned more than once");
                valid = false;
            }
            if (!literalMatches(field->type, value)) {
                errors.push_back("line " + str(annotation.line) + ": decorator field '" + name + "' expects " + displayName(field->type));
                valid = false;
            }
        }
        for (const PackField& field : fields) {
            if (!field.default_ && !assigned.contains(field.name)) {
                errors.push_back("line " + str(annotation.line) + ": decorator '@" + annotation.name + "' requires field '" + field.name + "'");
                valid = false;
            }
        }
        // A field whose default is sealed on the branch this application takes is not the application's to set.
        DecoratorMetadata::Applied applied;
        applied.declaration = declaration;
        applied.directApplication = annotation;
        for (const std::string& name : assigned) {
            if (!DecoratorMetadata::isFieldSealed(arena, applied, name)) continue;
            errors.push_back("line " + str(annotation.line) + ": decorator field '" + name + "' is sealed for this '@" + annotation.name +
                             "' and cannot be set here - its value follows from the other fields");
            valid = false;
        }
        return valid;
    }

    /** Reject obvious literal mistakes while leaving general CTCE expressions to type resolution. */
    bool literalMatches(const TypeRef& expected, const Expr& value) {
        const TypeRefNamed* n = as<TypeRefNamed>(expected);
        if (!n) return true;
        const std::string& name = n->name;
        switch (value.kind()) {
            // `@Log(level: .Warn)` - the field's declared type is what the dot meant.
            case ExprKind::InferredMember:
                inferredOwners.emplace_back(as<ExprInferredMember>(value), name);
                return true;
            case ExprKind::BoolLiteral: return name == "Bool";
            case ExprKind::StringLiteral:
            case ExprKind::StringTemplate: return name == "String";
            case ExprKind::CharLiteral: return name == "Char";
            case ExprKind::IntLiteral: return isIntegerType(name) || isFloatingType(name);
            case ExprKind::DoubleLiteral: return isFloatingType(name);
            case ExprKind::Unary: return literalMatches(expected, cast<ExprUnary>(value).operand);
            case ExprKind::IncDec: return literalMatches(expected, cast<ExprIncDec>(value).target);
            default: return true;
        }
    }

    void applyDecorator(const Site& site, const std::string& rootName, int32_t line, const std::unordered_set<std::string>& invalidDecorators,
                        std::vector<std::string>& errors) {
        const SpecSymbol* root = table.lookupSpec(rootName);
        if (!root) return;
        if (!root->isDecorator || invalidDecorators.count(rootName)) return;
        if (!allows(root->decoratorTargets, site.target)) {
            errors.push_back("line " + str(line) + ": decorator '@" + rootName + "' cannot target ." + enumName(site.target));
            return;
        }
        std::unordered_set<std::string> visitedDecorators;
        std::function<void(const std::string&)> expand = [&](const std::string& name) {
            const SpecSymbol* decorator = table.lookupSpec(name);
            if (!decorator) return;
            if (!visitedDecorators.insert(name).second) return;
            TraitConformance conformance;
            conformance.typeName = site.identity;
            conformance.contractName = name;
            conformance.isDecorator = true;
            if (!table.defineConformance(conformance)) {
                errors.push_back("line " + str(line) + ": duplicate decorator '" + name + "' on '" + site.identity + "'");
                return;
            }
            for (const DecoratorBinding& binding : decorator->decoratorBindings) {
                if (!allows(binding.targets, site.target)) continue;
                const SpecSymbol* bound = table.lookupSpec(binding.name);
                if (!bound) continue;
                if (bound->isDecorator) {
                    expand(binding.name);
                } else {
                    TraitConformance derived;
                    derived.typeName = site.identity;
                    derived.contractName = binding.name;
                    if (!bound->typeParams.empty()) {
                        derived.typeArgs.push_back(site.type);
                        derived.typeArgs.insert(derived.typeArgs.end(), binding.trailingTypeArgs.begin(), binding.trailingTypeArgs.end());
                    }
                    derived.isDecorator = true;
                    if (!table.defineConformance(derived)) {
                        errors.push_back("line " + str(line) + ": duplicate derived implementation of '" + binding.name + "' for '" +
                                         site.identity + "'");
                    }
                }
            }
        };
        expand(rootName);
    }

    GraphValidation validateGraphs() {
        OrderedSet<std::string> errors;
        std::unordered_set<std::string> invalid;
        for (const TopLevel& item : program.items) {
            const TopLevelDeco* declaration = as<TopLevelDeco>(item);
            if (!declaration) continue;
            for (const DecoratorBinding& binding : declaration->bindings) {
                if (declaration->targets.empty() || binding.targets.empty()) continue;
                bool intersects = false;
                for (DecoTarget t : declaration->targets) {
                    if (binding.targets.contains(t)) intersects = true;
                }
                if (!intersects) {
                    errors.add("line " + str(declaration->line) + ": binding '" + binding.name + "' in decorator '" + declaration->name +
                               "' can never match its declared targets");
                    invalid.insert(declaration->name);
                }
            }
            std::vector<DecoTarget> targets =
                declaration->targets.empty() ? allTargets() : std::vector<DecoTarget>(declaration->targets.begin(), declaration->targets.end());
            for (DecoTarget target : targets) {
                size_t before = errors.size();
                validateGraphForTarget(declaration->name, target, declaration->line, errors);
                if (errors.size() != before) invalid.insert(declaration->name);
            }
        }
        return {std::vector<std::string>(errors.begin(), errors.end()), invalid};
    }

    void validateGraphForTarget(const std::string& root, DecoTarget target, int32_t line, OrderedSet<std::string>& errors) {
        std::vector<std::string> path;
        OrderedMap<std::string, std::string> leafOrigins;
        OrderedMap<std::string, std::string> decoratorOrigins;
        std::function<void(const std::string&)> walk = [&](const std::string& name) {
            const SpecSymbol* decorator = table.lookupSpec(name);
            if (!decorator || !decorator->isDecorator) return;
            auto cycleAt = std::find(path.begin(), path.end(), name);
            if (cycleAt != path.end()) {
                std::vector<std::string> cycle(cycleAt, path.end());
                cycle.push_back(name);
                errors.add("line " + str(line) + ": recursive decorator binding: " + join(cycle, " -> "));
                return;
            }
            if (!allows(decorator->decoratorTargets, target)) {
                errors.add("line " + str(line) + ": decorator '" + name + "' in '" + root + "' cannot target ." + enumName(target));
                return;
            }
            std::vector<std::string> withName = path;
            withName.push_back(name);
            std::string decoratorOrigin = join(withName, " -> ");
            if (const std::string* first = decoratorOrigins.get(name)) {
                errors.add("line " + str(line) + ": duplicate decorator binding '" + name + "' via '" + *first + "' and '" + decoratorOrigin + "'");
                return;
            }
            decoratorOrigins.set(name, decoratorOrigin);
            path.push_back(name);
            for (const DecoratorBinding& binding : decorator->decoratorBindings) {
                if (!allows(binding.targets, target)) continue;
                const SpecSymbol* bound = table.lookupSpec(binding.name);
                if (!bound) {
                    errors.add("line " + str(line) + ": decorator '" + name + "' binds unknown spec or decorator '" + binding.name + "'");
                    continue;
                }
                if (bound->isDecorator) {
                    if (!binding.trailingTypeArgs.empty()) {
                        errors.add("line " + str(line) + ": decorator binding '" + binding.name + "' cannot have generic arguments");
                    } else {
                        walk(binding.name);
                    }
                } else {
                    size_t expectedTrailing = bound->typeParams.empty() ? 0 : bound->typeParams.size() - 1;
                    if (binding.trailingTypeArgs.size() != expectedTrailing) {
                        errors.add("line " + str(line) + ": binding '" + binding.name + "' expects " + str((long long)expectedTrailing) +
                                   " trailing type argument(s), got " + str((long long)binding.trailingTypeArgs.size()));
                        continue;
                    }
                    std::vector<std::string> shown;
                    for (const TypeRef& t : binding.trailingTypeArgs) shown.push_back(toString(t));
                    std::string key = binding.name + "<" + join(shown, ",") + ">";
                    std::vector<std::string> originPath = path;
                    originPath.push_back(binding.name);
                    std::string origin = join(originPath, " -> ");
                    if (const std::string* first = leafOrigins.get(key)) {
                        errors.add("line " + str(line) + ": duplicate decorator binding '" + key + "' via '" + *first + "' and '" + origin + "'");
                    } else {
                        leafOrigins.set(key, origin);
                    }
                }
            }
            path.pop_back();
        };
        walk(root);
    }

    std::vector<Site> collectSites() {
        std::vector<Site> sites;
        auto namedType = [&](const std::string& name) {
            std::vector<TypeRef> args;
            if (const StructType* s = table.lookupStruct(name)) {
                for (const std::string& p : s->typeParams) args.push_back(named(arena, p));
            }
            return named(arena, name, std::move(args));
        };
        auto addFunction = [&](const std::optional<std::string>& owner, const FuncDecl& function) {
            std::string identity = owner ? *owner + "." + function.name : function.name;
            DecoTarget target = DecoTarget::Func;
            if (function.isUniversalInfix) target = DecoTarget::Func;
            else if (function.memberCallStyle == MemberCallStyle::PROPERTY) target = DecoTarget::Prop;
            else if (function.name == "ctor") target = DecoTarget::Ctor;
            else if (function.name == "dtor") target = DecoTarget::Dtor;
            else if (function.isTask) target = DecoTarget::AsyncFunc;
            TypeRef returnType = function.returnType.isExplicit() ? function.returnType.ref : named(arena, "Any");
            TypeRef type;
            if (target == DecoTarget::Prop) {
                type = returnType;
            } else {
                TypeRefFunction f;
                for (const Param& p : function.params) f.params.push_back(p.type);
                f.ret = returnType;
                type = make(arena, std::move(f));
            }
            sites.push_back({identity, target, type, function.annotations});
            for (const Param& param : function.params) {
                sites.push_back({identity + "." + param.name, DecoTarget::Param, param.type, param.annotations});
            }
        };
        for (const TopLevel& item : program.items) {
            switch (item.kind()) {
                case TopLevelKind::Pack: {
                    const TopLevelPack& p = cast<TopLevelPack>(item);
                    sites.push_back({p.name, DecoTarget::Pack, namedType(p.name), p.annotations});
                    for (const PackField& f : p.fields) sites.push_back({p.name + "." + f.name, DecoTarget::Field, f.type, f.annotations});
                    break;
                }
                case TopLevelKind::Enum: {
                    const TopLevelEnum& e = cast<TopLevelEnum>(item);
                    sites.push_back({e.name, DecoTarget::Enum, named(arena, e.name), e.annotations});
                    for (size_t i = 0; i < e.variants.size(); i++) {
                        sites.push_back({e.name + "." + e.variants[i], DecoTarget::EnumValue, named(arena, e.name), at(e.variantAnnotations, (int64_t)i)});
                    }
                    break;
                }
                case TopLevelKind::Fail: {
                    const TopLevelFail& f = cast<TopLevelFail>(item);
                    sites.push_back({f.name, DecoTarget::Error, named(arena, f.name), f.annotations});
                    for (size_t i = 0; i < f.variants.size(); i++) {
                        sites.push_back({f.name + "." + f.variants[i], DecoTarget::ErrorValue, named(arena, f.name), at(f.variantAnnotations, (int64_t)i)});
                    }
                    break;
                }
                case TopLevelKind::Deco: {
                    const TopLevelDeco& d = cast<TopLevelDeco>(item);
                    sites.push_back({d.name, DecoTarget::Annot, named(arena, d.name), d.annotations});
                    break;
                }
                case TopLevelKind::Func: addFunction(std::nullopt, cast<TopLevelFunc>(item).decl); break;
                case TopLevelKind::Impl: {
                    const TopLevelImpl& impl = cast<TopLevelImpl>(item);
                    // An oper-impl block is itself an `.Oper` site with its own identity.
                    bool isOperBlock = std::any_of(impl.methods.begin(), impl.methods.end(), [](const FuncDecl& m) {
                        return Operators::isMember(m.name);
                    });
                    if (isOperBlock) {
                        std::string identity = impl.typeName + "#imploper@" + str(impl.line) + ":" + str(impl.column);
                        sites.push_back({identity, DecoTarget::Oper, namedType(impl.typeName), impl.annotations});
                    }
                    for (const FuncDecl& m : impl.methods) addFunction(impl.typeName, m);
                    break;
                }
                case TopLevelKind::Solo: {
                    const TopLevelSolo& s = cast<TopLevelSolo>(item);
                    sites.push_back({s.name, DecoTarget::Pack, namedType(s.name), s.annotations});
                    for (const PackField& f : s.fields) sites.push_back({s.name + "." + f.name, DecoTarget::Field, f.type, f.annotations});
                    for (const FuncDecl& m : s.methods) addFunction(s.name, m);
                    break;
                }
                case TopLevelKind::Slot: {
                    const TopLevelSlot& s = cast<TopLevelSlot>(item);
                    sites.push_back({s.name, DecoTarget::VariantEnum, named(arena, s.name), s.annotations});
                    break;
                }
                case TopLevelKind::TypeAlias: {
                    const TopLevelTypeAlias& a = cast<TopLevelTypeAlias>(item);
                    sites.push_back({a.name, DecoTarget::TypeAlias, a.type, a.annotations});
                    break;
                }
                case TopLevelKind::Test: {
                    const TopLevelTest& t = cast<TopLevelTest>(item);
                    sites.push_back({t.name, DecoTarget::Test, named(arena, "Unit"), t.annotations});
                    break;
                }
                case TopLevelKind::Bridge: {
                    const TopLevelBridge& b = cast<TopLevelBridge>(item);
                    sites.push_back({b.target, DecoTarget::Bridge, named(arena, "Any"), b.annotations});
                    break;
                }
                case TopLevelKind::VarDecl: {
                    const TopLevelVarDecl& v = cast<TopLevelVarDecl>(item);
                    sites.push_back({v.name, DecoTarget::Var, v.type ? v.type : named(arena, "Any"), v.annotations});
                    break;
                }
                case TopLevelKind::FinDecl: {
                    const TopLevelFinDecl& v = cast<TopLevelFinDecl>(item);
                    sites.push_back({v.name, DecoTarget::Fin, v.type ? v.type : named(arena, "Any"), v.annotations});
                    break;
                }
                case TopLevelKind::LetDecl: {
                    const TopLevelLetDecl& v = cast<TopLevelLetDecl>(item);
                    sites.push_back({v.name, DecoTarget::Let, v.type ? v.type : named(arena, "Any"), v.annotations});
                    break;
                }
                default: break;
            }
        }
        std::vector<Site> distinct;
        std::unordered_set<std::string> seen;
        for (Site& s : sites) {
            if (seen.insert(s.identity + '\x1f' + enumName(s.target)).second) distinct.push_back(std::move(s));
        }
        return distinct;
    }
};

}  // namespace

std::vector<std::string> resolve(Arena& arena, const Program& program, SymbolTable& table) {
    Resolver resolver{arena, program, table, {}};
    return resolver.resolve();
}

}  // namespace DecoratorResolver
}  // namespace azora
