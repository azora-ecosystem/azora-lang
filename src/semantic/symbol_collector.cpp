// The symbol collector (see symbol_collector.h).
#include "semantic/symbol_collector.h"

#include "base/chars.h"
#include "base/collections.h"
#include "base/failure.h"
#include "base/text.h"
#include "frontend/ast_util.h"
#include "frontend/operators.h"
#include "frontend/use_as_template.h"
#include "ir/mangling.h"
#include "semantic/constraints.h"
#include "semantic/decorator_resolver.h"
#include "semantic/type_function_evaluator.h"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace azora {
namespace SymbolCollector {

namespace {

using TypeParams = OrderedSet<std::string>;
using Params = std::vector<std::pair<std::string, IrType>>;

bool isWordChar(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'; }

/** [text] with every whole-word `Self` replaced by [replacement]. */
std::string replaceSelfWord(const std::string& text, const std::string& replacement) {
    std::string out;
    size_t i = 0;
    while (i < text.size()) {
        if (text.compare(i, 4, "Self") == 0 && (i == 0 || !isWordChar(text[i - 1])) &&
            (i + 4 == text.size() || !isWordChar(text[i + 4]))) {
            out += replacement;
            i += 4;
        } else {
            out += text[i++];
        }
    }
    return out;
}

TypeParams setOf(const std::vector<std::string>& names) {
    TypeParams out;
    for (const std::string& n : names) out.add(n);
    return out;
}

std::unordered_set<std::string> unorderedOf(const TypeParams& names) { return {names.begin(), names.end()}; }

const char* spelled(ParamModifier modifier) {
    switch (modifier) {
        case ParamModifier::SHARED: return "&";
        case ParamModifier::EXCLUSIVE: return "!";
        case ParamModifier::NONE: return "";
    }
    return "";
}

struct Collector {
    Arena& arena;
    const Program& program;
    SymbolTable& table;
    std::vector<TypeFunctionDecl> typeFunctions;

    IrType named(const std::string& name, std::vector<IrType> args = {}) {
        IrTypeNamed n;
        n.name = name;
        n.args = std::move(args);
        return make(arena, std::move(n));
    }

    TypeRef namedRef(const std::string& name, std::vector<TypeRef> args = {}) {
        TypeRefNamed n;
        n.name = name;
        n.args = std::move(args);
        return make(arena, std::move(n));
    }

    /** The index of [typeParams] that [ref] names outright, or -1. */
    int32_t typeParamIndexOf(const TypeRef& ref, const std::vector<std::string>& typeParams) {
        const TypeRefNamed* n = as<TypeRefNamed>(ref);
        std::string name = n && n->args.empty() ? n->name : "";
        auto found = std::find(typeParams.begin(), typeParams.end(), name);
        return found == typeParams.end() ? -1 : (int32_t)(found - typeParams.begin());
    }

    IrType resolveType(const TypeRef& ref, const TypeParams& typeParams = {}) {
        return IrTypes::resolve(arena, TypeFunctionEvaluator::resolve(arena, ref, typeFunctions, {}, unorderedOf(typeParams)), typeParams);
    }

    /** Two impls of one operator family for one type that differ only in `Out`: the second is the error. */
    std::optional<std::string> outConflict(const TopLevelImpl& item, const TopLevelSpec& spec, OrderedMap<std::string, std::string>& seen) {
        auto outAt = std::find(spec.typeParams.begin(), spec.typeParams.end(), "Out");
        if (outAt == spec.typeParams.end()) return std::nullopt;
        size_t outIndex = (size_t)(outAt - spec.typeParams.begin());
        std::vector<std::string> args;
        for (size_t index = 0; index < spec.typeParams.size(); index++) {
            TypeRef written;
            if (index < item.traitArgs.size()) {
                written = item.traitArgs[index];
            } else if (const TypeRef* fallback = spec.typeDefaults.get(spec.typeParams[index])) {
                written = *fallback;
            } else {
                return std::nullopt;
            }
            args.push_back(replaceSelfWord(toString(written), item.typeName));
        }
        if (!item.traitName) return std::nullopt;
        std::string key = item.typeName + '\x1f' + *item.traitName;
        for (size_t index = 0; index < args.size(); index++) {
            if (index != outIndex) key += '\x1f' + args[index];
        }
        const std::string& out = args[outIndex];
        const std::string* found = seen.get(key);
        if (!found) {
            seen.set(key, out);
            return std::nullopt;
        }
        std::string earlier = *found;
        if (earlier == out) return std::nullopt;
        auto shown = [&](const std::string& result) {
            std::vector<std::string> parts;
            for (size_t i = 0; i < args.size(); i++) parts.push_back(i == outIndex ? result : args[i]);
            return "'" + spec.name + "<" + join(parts, ", ") + ">'";
        };
        return "line " + str(item.line) + ": two impls of '" + spec.name + "' for '" + item.typeName + "' differ only in Out - " +
               shown(earlier) + " and " + shown(out) +
               " both match the same operands; a family's result type is fixed per Rhs - merge them or change the Rhs";
    }

    /** Every `impl Step<…>` after the first for its type (compared structurally). */
    std::unordered_set<std::string> secondStepKeys() {
        std::unordered_set<std::string> stepping;
        std::unordered_set<std::string> keys;
        for (const TopLevel& item : program.items) {
            const TopLevelImpl* impl = as<TopLevelImpl>(item);
            if (!impl || !isStepImpl(*impl)) continue;
            if (!stepping.insert(impl->typeName).second) keys.insert(structuralKey(item));
        }
        return keys;
    }

    static bool isStepImpl(const TopLevelImpl& impl) {
        return impl.traitName && substringAfterLast(*impl.traitName, "__") == Intrinsics::STEP;
    }

    bool isSecondStep(const TopLevel& item, const std::unordered_set<std::string>& keys) {
        const TopLevelImpl* impl = as<TopLevelImpl>(item);
        if (keys.empty() || !impl || !isStepImpl(*impl)) return false;
        return keys.count(structuralKey(item)) != 0;
    }

    std::optional<std::string> receiverMismatch(const TopLevelImpl& impl, const FuncDecl& requirement, const FuncDecl& written) {
        std::string member = "'" + impl.typeName + "." + written.name + "'";
        std::string required = "'" + impl.traitName.value_or("null") + "." + requirement.name + "'";
        std::string line = "line " + str(written.line) + ": ";
        if (requirement.declaresReceiver && !written.declaresReceiver) {
            return line + member + " is written without a receiver, so it is a member of the type, but " + required +
                   " is a member of a value; write 'func " + spelled(requirement.receiverModifier) + "." + written.name + "(…)'";
        }
        if (!requirement.declaresReceiver && written.declaresReceiver) {
            return line + member + " takes a receiver, but " + required + " is a member of the type; drop the receiver";
        }
        if (!requirement.declaresReceiver) return std::nullopt;
        if (requirement.receiverModifier == ParamModifier::NONE) return std::nullopt;
        if (written.receiverModifier == ParamModifier::SHARED) return std::nullopt;
        if (requirement.receiverModifier == ParamModifier::EXCLUSIVE && written.receiverModifier == ParamModifier::EXCLUSIVE) return std::nullopt;
        if (written.receiverModifier == ParamModifier::EXCLUSIVE) {
            return line + member + " changes its receiver ('!.'), but " + required +
                   " promises callers it only reads it ('&.'); a caller holding the value as '" + impl.traitName.value_or("null") +
                   "' through a shared borrow would see it change";
        }
        return line + member + " takes its receiver by ownership, but " + required + " only borrows it ('" +
               spelled(requirement.receiverModifier) + ".'); the caller keeps the value";
    }

    std::string spelledBounds(const std::vector<Bounds::Bound>& extra) {
        std::vector<std::string> parts;
        for (const Bounds::Bound& b : extra) parts.push_back(Bounds::shown(b));
        return join(parts, ", ");
    }

    std::optional<std::string> boundMismatch(const TopLevelImpl& impl, const FuncDecl& requirement, const FuncDecl& written,
                                             const Expr& ownerClause, const TopLevelSpec* spec) {
        std::string traitName = impl.traitName.value_or("null");
        // The spec member's parameters, spelled as the implementation names them.
        OrderedMap<std::string, TypeRef> renamed;
        size_t pairs = std::min(requirement.typeParams.size(), written.typeParams.size());
        for (size_t i = 0; i < pairs; i++) renamed.set(requirement.typeParams[i], namedRef(written.typeParams[i]));
        for (size_t index = 0; index < written.typeParams.size(); index++) {
            const std::string& param = written.typeParams[index];
            Bounds::BoundSet demanded = Bounds::required(written.whereClause, param);
            if (demanded.items.empty()) continue;
            std::optional<std::string> counterpart;
            if (index < requirement.typeParams.size()) counterpart = requirement.typeParams[index];
            Bounds::BoundSet promised;
            if (counterpart) {
                Bounds::BoundSet substitutedSet;
                for (const Bounds::Bound& b : Bounds::required(requirement.whereClause, *counterpart).items) {
                    substitutedSet.add(Bounds::substituted(arena, b, renamed));
                }
                promised = Bounds::implied(arena, substitutedSet, table, param);
            }
            std::vector<Bounds::Bound> extra;
            for (const Bounds::Bound& b : demanded.items) {
                if (!Bounds::includes(arena, promised.items, Bounds::withDefaults(arena, b, std::optional<std::string>(param), &table), &table)) {
                    extra.push_back(b);
                }
            }
            if (extra.empty()) continue;
            return "line " + str(written.line) + ": '" + impl.typeName + "." + written.name + "' requires '" + param + ": " +
                   spelledBounds(extra) + "', which '" + traitName + "." + requirement.name + "' does not promise for '" +
                   counterpart.value_or(param) + "'; a caller through '" + traitName +
                   "' may pass any type there - bound the spec member, or drop the bound here";
        }
        return ownerBoundMismatch(impl, requirement, written, ownerClause, spec);
    }

    /** The same for what [written] demands of the implementing type's own parameters. */
    std::optional<std::string> ownerBoundMismatch(const TopLevelImpl& impl, const FuncDecl& requirement, const FuncDecl& written,
                                                  const Expr& ownerClause, const TopLevelSpec* spec) {
        std::string traitName = impl.traitName.value_or("null");
        std::vector<std::string> ownerParams = impl.typeParams;
        if (ownerParams.empty()) {
            if (const StructType* s = table.lookupStruct(impl.typeName)) ownerParams = s->typeParams;
        }
        for (const std::string& param : ownerParams) {
            if (contains(written.typeParams, param)) continue;
            Bounds::BoundSet demanded = Bounds::required(written.whereClause, param);
            if (demanded.items.empty()) continue;
            Bounds::BoundSet withSpec = Bounds::required(ownerClause, param);
            // A conditional implementation's members may rely on its condition.
            for (const Bounds::Bound& b : Bounds::required(impl.whereClause, param).items) withSpec.add(b);
            if (spec) {
                size_t n = std::min(spec->typeParams.size(), impl.traitArgs.size());
                for (size_t i = 0; i < n; i++) {
                    const TypeRefNamed* arg = as<TypeRefNamed>(impl.traitArgs[i]);
                    if (!arg || !arg->args.empty() || arg->name != param) continue;
                    for (const Bounds::Bound& b : Bounds::required(spec->whereClause, spec->typeParams[i]).items) withSpec.add(b);
                    for (const Bounds::Bound& b : Bounds::required(requirement.whereClause, spec->typeParams[i]).items) withSpec.add(b);
                }
            }
            Bounds::BoundSet promised = Bounds::implied(arena, withSpec, table, param);
            std::vector<Bounds::Bound> extra;
            for (const Bounds::Bound& b : demanded.items) {
                if (!Bounds::includes(arena, promised.items, Bounds::withDefaults(arena, b, std::optional<std::string>(param), &table), &table)) {
                    extra.push_back(b);
                }
            }
            if (extra.empty()) continue;
            std::string spelledExtra = spelledBounds(extra);
            std::vector<std::string> traitArgs;
            for (const TypeRef& arg : impl.traitArgs) traitArgs.push_back(toString(arg));
            std::string spelledTrait = traitName + (traitArgs.empty() ? "" : "<" + join(traitArgs, ", ") + ">");
            std::vector<std::string> targetParams;
            for (const std::string& p : ownerParams) targetParams.push_back(p == param ? p + ": " + spelledExtra : p);
            std::string member = Operators::isMember(written.name) ? Operators::written(written.name) : written.name;
            return "line " + str(written.line) + ": '" + impl.typeName + "." + member + "' requires '" + param + ": " + spelledExtra +
                   "', which '" + traitName + "." + requirement.name + "' does not promise; a caller through '" + traitName +
                   "' may hold a '" + impl.typeName + "' of any '" + param + "' - bound the spec member (a 'where' clause on '" +
                   traitName + "." + requirement.name + "'), make the implementation conditional ('impl " + spelledTrait + " for " +
                   impl.typeName + "<" + join(targetParams, ", ") + ">'), bound the type ('pack " + impl.typeName + "<" + param + ": " +
                   spelledExtra + ">'), or drop the bound here";
        }
        return std::nullopt;
    }

    std::string callbackTraitMethodName(const std::string& traitName, const std::vector<TypeRef>& traitArgs,
                                        const std::optional<SpecCallback>& callback) {
        if (callback && callback->useAsTemplate) return UseAsTemplate::expand(*callback->useAsTemplate, callback->typeParams, traitArgs);
        if (traitName.empty()) return "callback";
        std::u16string chars = units(traitName);
        chars[0] = lowercaseChar(chars[0]);
        return encodeUtf8(chars);
    }

    /** A name declared by two fields of the same type: the second would be unreachable. */
    void reportDuplicateFields(const std::string& owner, const std::vector<PackField>& fields, int32_t line, std::vector<std::string>& errors) {
        std::unordered_set<std::string> seen;
        for (const PackField& field : fields) {
            if (!field.repeats.empty() || field.condition) continue;
            if (contains(field.name, '$')) continue;
            if (!seen.insert(field.name).second) {
                errors.push_back("line " + str(line) + ": '" + owner + "' declares field '" + field.name + "' more than once");
            }
        }
    }

    // Only look past statements that neither shadow a parameter nor return a
    // different value. In particular a conditional early return is opaque.
    static bool fallsThrough(const Stmt& stmt) {
        if (const StmtIf* branch = as<StmtIf>(stmt)) {
            return std::all_of(branch->thenBranch.begin(), branch->thenBranch.end(), fallsThrough) &&
                   (!branch->elseBranch || std::all_of(branch->elseBranch->begin(), branch->elseBranch->end(), fallsThrough));
        }
        return is<StmtExprStmt>(stmt) || is<StmtMemberAssign>(stmt);
    }

    static Expr directReturn(const FuncDecl& decl) {
        if (decl.body.empty() || !IrTypes::borrowOf(decl.returnType.ref)) return {};
        const StmtReturn* result = as<StmtReturn>(decl.body.back());
        if (!result || !std::all_of(decl.body.begin(), decl.body.end() - 1, fallsThrough)) return {};
        return result->value;
    }

    void defineBuiltin(const std::string& name, const std::string& param, const IrType& paramType, const IrType& returnType) {
        if (table.lookupFunction(name)) return;
        FunctionSymbol symbol;
        symbol.name = name;
        symbol.params = {{param, paramType}};
        symbol.returnType = returnType;
        table.defineFunction(std::move(symbol));
    }

    void registerBuiltins() {
        // Debug-build line marker (see frontend.DebugInstrumenter).
        defineBuiltin("__dbg", "line", IrTypes::intType(), IrTypes::unit());
        defineBuiltin("__purge", "value", IrTypes::any(), IrTypes::unit());
        // `delay ms` suspends the current task for that many milliseconds.
        defineBuiltin("__delay", "ms", IrTypes::any(), IrTypes::unit());
        defineBuiltin("async", "thunk", IrTypes::any(), make(arena, IrTypeTask{IrTypes::any()}));
    }

    template <class F>
    void guarded(int32_t line, std::vector<std::string>& errors, F&& f) {
        try {
            f();
        } catch (const CompileFailure& e) {
            errors.push_back("line " + str(line) + ": " + e.message);
        }
    }

    static OrderedSet<int32_t> indicesWith(const std::vector<Param>& params, ParamModifier modifier) {
        OrderedSet<int32_t> out;
        for (size_t i = 0; i < params.size(); i++) {
            if (params[i].modifier == modifier) out.add((int32_t)i);
        }
        return out;
    }

    static OrderedSet<int32_t> returned(const std::vector<Param>& params, int32_t offset) {
        OrderedSet<int32_t> out;
        for (size_t i = 0; i < params.size(); i++) {
            if (params[i].returnsOwnership) out.add((int32_t)i + offset);
        }
        return out;
    }

    static OrderedMap<int32_t, Expr> defaultsOf(const std::vector<Param>& params, int32_t offset) {
        OrderedMap<int32_t, Expr> out;
        for (size_t i = 0; i < params.size(); i++) {
            if (params[i].defaultValue) out.set((int32_t)i + offset, params[i].defaultValue);
        }
        return out;
    }

    static std::vector<std::string> namesOf(const Params& params) {
        std::vector<std::string> out;
        for (const auto& p : params) out.push_back(p.first);
        return out;
    }

    const TopLevelSpec* specNamed(const std::string& name) {
        for (const TopLevel& item : program.items) {
            const TopLevelSpec* spec = as<TopLevelSpec>(item);
            if (spec && spec->name == name) return spec;
        }
        return nullptr;
    }

    std::vector<std::string> collect() {
        typeFunctions = program.typeFunctions;
        std::vector<std::string> errors;
        // A second type function with the same name and parameter shape.
        OrderedMap<std::string, std::vector<const TypeFunctionDecl*>> overloads;
        for (const TypeFunctionDecl& d : typeFunctions) {
            std::string key = d.name + '\x1f';
            for (const TypeFunctionParam& p : d.params) key += p.variadic ? '1' : '0';
            overloads.getOrPut(key, {}).push_back(&d);
        }
        for (const auto& [_, duplicates] : overloads) {
            if (duplicates.size() > 1) {
                errors.push_back("line " + str(duplicates[1]->line) + ": type function '" + substringAfterLast(duplicates[1]->name, "__") +
                                 "' already has this overload");
            }
        }
        if (!errors.empty()) return errors;

        registerBuiltins();

        // Aliases first, so imported aliases take part in field layout and signatures.
        for (const TopLevel& item : program.items) {
            if (const TopLevelTypeAlias* alias = as<TopLevelTypeAlias>(item)) {
                TypeRef resolved = TypeFunctionEvaluator::resolve(arena, alias->type, typeFunctions);
                table.defineAlias(alias->name, resolved);
                IrTypes::aliases().set(alias->name, resolved);
            }
        }

        // Global fin declarations as variables in a global scope
        table.pushScope();
        for (const TopLevel& item : program.items) {
            switch (item.kind()) {
                case TopLevelKind::FinDecl: {
                    const TopLevelFinDecl& fin = cast<TopLevelFinDecl>(item);
                    guarded(fin.line, errors, [&] {
                        IrType initType = inferExprType(fin.initializer, {});
                        IrType type = fin.type ? resolveType(fin.type) : (initType ? initType : IrTypes::intType());
                        VariableSymbol symbol;
                        symbol.name = fin.name;
                        symbol.type = type;
                        symbol.mutable_ = false;
                        symbol.visibility = fin.visibility;
                        table.defineVariable(std::move(symbol));
                    });
                    break;
                }
                case TopLevelKind::VarDecl: {
                    const TopLevelVarDecl& var = cast<TopLevelVarDecl>(item);
                    if (!var.threadlocal) break;
                    guarded(var.line, errors, [&] {
                        IrType initType = inferExprType(var.initializer, {});
                        IrType type = var.type ? resolveType(var.type) : (initType ? initType : IrTypes::intType());
                        VariableSymbol symbol;
                        symbol.name = var.name;
                        symbol.type = type;
                        symbol.mutable_ = true;
                        symbol.visibility = var.visibility;
                        symbol.valueMutable = var.valueMutable;
                        table.defineVariable(std::move(symbol));
                    });
                    break;
                }
                case TopLevelKind::Bridge:
                    for (const BridgeValue& value : cast<TopLevelBridge>(item).values) {
                        guarded(value.line, errors, [&] {
                            IrType type = resolveType(value.type);
                            VariableSymbol symbol;
                            symbol.name = value.name;
                            symbol.type = type;
                            symbol.mutable_ = value.mutable_;
                            table.defineVariable(std::move(symbol));
                        });
                    }
                    break;
                default: break;
            }
        }

        // Infix operators declared via `meta .Infix("op")`: a free function named `op` is callable as `a op b`.
        const OrderedSet<std::string>& infixOps = program.infixOperators;
        for (const TopLevel& item : program.items) {
            const TopLevelFunc* f = as<TopLevelFunc>(item);
            if (!f) continue;
            const FuncDecl& func = f->decl;
            guarded(func.line, errors, [&] {
                TypeParams tpSet = setOf(func.typeParams);
                Params params;
                for (const Param& p : func.params) params.emplace_back(p.name, resolveType(p.type, tpSet));
                IrType returnType = func.returnType.isExplicit() ? resolveType(func.returnType.ref, tpSet) : undeclaredReturnType(func, params);
                FunctionSymbol symbol;
                symbol.name = func.name;
                symbol.params = params;
                symbol.returnType = returnType;
                symbol.returnTypeRef = func.returnType.ref;
                symbol.directReturn = directReturn(func);
                for (const Param& p : func.params) symbol.paramTypeRefs.push_back(p.type);
                symbol.whereClause = func.whereClause;
                symbol.isInline = func.isInline;
                symbol.typeParams = func.typeParams;
                for (const Param& p : func.params) symbol.paramNames.push_back(p.name);
                symbol.defaults = defaultsOf(func.params, 0);
                // Variadic only when declared with the `...T` syntax.
                symbol.isVariadic = !func.params.empty() && func.params.back().variadic;
                symbol.isTask = func.isTask;
                symbol.isUnsafe = func.isUnsafe;
                symbol.visibility = func.visibility;
                symbol.memberCallStyle = func.memberCallStyle;
                symbol.exclusiveParams = indicesWith(func.params, ParamModifier::EXCLUSIVE);
                symbol.sharedParams = indicesWith(func.params, ParamModifier::SHARED);
                symbol.returnedParams = returned(func.params, 0);
                table.defineFunction(std::move(symbol));
                std::string shortName = substringAfterLast(func.name, "__");
                // A free function named by a bodyless infix macro is callable as an infix method on any receiver.
                if (func.isUniversalInfix || infixOps.contains(shortName)) table.defineUniversalInfix(shortName, func.name);
            });
        }

        // Bridge (FFI extern) function signatures
        for (const TopLevel& item : program.items) {
            const TopLevelBridge* bridge = as<TopLevelBridge>(item);
            if (!bridge) continue;
            for (const BridgeSig& sig : bridge->funcs) {
                guarded(sig.line, errors, [&] {
                    TypeParams tpSet = setOf(sig.typeParams);
                    Params params;
                    for (const Param& p : sig.params) params.emplace_back(p.name, resolveType(p.type, tpSet));
                    IrType ret = resolveType(sig.returnType, tpSet);
                    FunctionSymbol symbol;
                    symbol.name = sig.name;
                    symbol.params = params;
                    symbol.returnType = ret;
                    symbol.isInline = false;
                    symbol.typeParams = sig.typeParams;
                    for (const Param& p : sig.params) symbol.paramNames.push_back(p.name);
                    symbol.exclusiveParams = indicesWith(sig.params, ParamModifier::EXCLUSIVE);
                    symbol.sharedParams = indicesWith(sig.params, ParamModifier::SHARED);
                    symbol.returnedParams = returned(sig.params, 0);
                    symbol.isBridge = true;
                    symbol.isForeign = isForeign(*bridge);
                    table.defineFunction(std::move(symbol));
                });
            }
        }

        // Solo (singleton struct) declarations
        for (const TopLevel& item : program.items) {
            const TopLevelSolo* solo = as<TopLevelSolo>(item);
            if (!solo) continue;
            guarded(solo->line, errors, [&] {
                std::vector<StructField> fields;
                for (const PackField& f : solo->fields) {
                    // A solo is a singleton and has no type parameters.
                    StructField field;
                    field.name = f.name;
                    field.type = resolveType(f.type);
                    field.mutable_ = f.mutable_;
                    field.visibility = f.visibility;
                    field.default_ = f.default_;
                    field.isUnsafe = f.isUnsafe;
                    fields.push_back(std::move(field));
                }
                reportDuplicateFields(solo->name, solo->fields, solo->line, errors);
                StructType structType;
                structType.name = solo->name;
                structType.fields = std::move(fields);
                structType.visibility = solo->visibility;
                table.defineStruct(std::move(structType));
                // Methods registered as Type_method (like impl)
                for (const FuncDecl& method : solo->methods) {
                    std::string mangled = solo->name + "_" + method.name;
                    Params params;
                    params.emplace_back(method.receiverName, named(solo->name));
                    for (const Param& p : method.params) params.emplace_back(p.name, resolveType(p.type));
                    IrType returnType = method.returnType.isExplicit() ? resolveType(method.returnType.ref) : undeclaredReturnType(method, params);
                    FunctionSymbol symbol;
                    symbol.name = mangled;
                    symbol.params = params;
                    symbol.returnType = returnType;
                    symbol.isInline = method.isInline;
                    symbol.paramNames = namesOf(params);
                    // Offset by one: `self` is parameter 0.
                    symbol.defaults = defaultsOf(method.params, 1);
                    symbol.visibility = method.visibility;
                    symbol.memberCallStyle = method.memberCallStyle;
                    symbol.returnTypeRef = method.returnType.ref;
                    table.defineFunction(std::move(symbol));
                    table.defineMethod(solo->name, method.name, mangled);
                }
            });
        }

        // Pack (struct) declarations
        for (const TopLevel& item : program.items) {
            const TopLevelPack* pack = as<TopLevelPack>(item);
            if (!pack) continue;
            guarded(pack->line, errors, [&] {
                TypeParams tpSet = setOf(pack->typeParams);
                std::vector<StructField> fields;
                for (const PackField& f : pack->fields) {
                    StructField field;
                    field.name = f.name;
                    field.type = resolveType(f.type, tpSet);
                    field.mutable_ = f.mutable_;
                    field.visibility = f.visibility;
                    field.default_ = f.default_;
                    field.typeParamIndex = typeParamIndexOf(f.type, pack->typeParams);
                    field.isUnsafe = f.isUnsafe;
                    field.typeRef = f.type;
                    fields.push_back(std::move(field));
                }
                reportDuplicateFields(pack->name, pack->fields, pack->line, errors);
                StructType structType;
                structType.name = pack->name;
                structType.fields = std::move(fields);
                structType.typeParams = pack->typeParams;
                structType.visibility = pack->visibility;
                structType.isBridge = pack->isBridge;
                structType.isUnion = pack->isUnion;
                structType.literalKind = pack->literalKind;
                table.defineStruct(std::move(structType));
            });
        }

        // Globals were registered before the packs: re-infer the ones left to inference.
        for (const TopLevel& item : program.items) {
            std::string name;
            Expr initializer;
            TypeRef annotated;
            bool isMutable = false;
            if (const TopLevelFinDecl* fin = as<TopLevelFinDecl>(item)) {
                name = fin->name;
                initializer = fin->initializer;
                annotated = fin->type;
            } else if (const TopLevelVarDecl* var = as<TopLevelVarDecl>(item); var && var->threadlocal) {
                name = var->name;
                initializer = var->initializer;
                annotated = var->type;
                isMutable = true;
            } else {
                continue;
            }
            if (annotated) continue;
            IrType inferred;
            try {
                inferred = inferExprType(initializer, {});
            } catch (const CompileFailure&) {
                inferred = IrType{};
            }
            if (!inferred) continue;
            VariableSymbol symbol;
            symbol.name = name;
            symbol.type = inferred;
            symbol.mutable_ = isMutable;
            table.defineVariable(std::move(symbol));
        }

        // Enum declarations
        for (const TopLevel& item : program.items) {
            const TopLevelEnum* e = as<TopLevelEnum>(item);
            if (!e) continue;
            guarded(e->line, errors, [&] {
                table.defineEnum(e->name, e->variants);
                // `enum Key: Int { W(87) }` - recorded so the resolver and lowering read one table.
                if (e->valueType) {
                    EnumValues values;
                    values.type = resolveType(e->valueType);
                    size_t n = std::min(e->variants.size(), e->caseValues.size());
                    for (size_t i = 0; i < n; i++) values.cases.emplace_back(e->variants[i], e->caseValues[i]);
                    table.defineEnumValues(e->name, std::move(values));
                }
            });
        }

        // Fail (error-set) declarations
        for (const TopLevel& item : program.items) {
            const TopLevelFail* f = as<TopLevelFail>(item);
            if (!f) continue;
            guarded(f->line, errors, [&] { table.defineFail(f->name, f->variants); });
        }

        // Tagged unions (`variant enum` / `variant error`)
        for (const TopLevel& item : program.items) {
            const TopLevelSlot* slot = as<TopLevelSlot>(item);
            if (!slot) continue;
            guarded(slot->line, errors, [&] {
                SlotVariants variants;
                for (const SlotVariant& v : slot->variants) {
                    std::vector<IrType> payload;
                    for (const TypeRef& t : v.payloadTypes) payload.push_back(resolveType(t));
                    variants.emplace_back(v.name, std::move(payload));
                }
                table.defineSlot(slot->name, std::move(variants));
                // A `variant error` is also an error set.
                if (slot->isError) {
                    std::vector<std::string> names;
                    for (const SlotVariant& v : slot->variants) names.push_back(v.name);
                    table.defineFail(slot->name, std::move(names));
                }
            });
        }

        // A type steps one way: a second `impl Step<…>` for it is refused, and none of its members are registered.
        std::unordered_set<std::string> secondSteps = secondStepKeys();
        for (const TopLevel& item : program.items) {
            if (isSecondStep(item, secondSteps)) {
                const TopLevelImpl& impl = cast<TopLevelImpl>(item);
                errors.push_back("line " + str(impl.line) + ": '" + substringAfterLast(impl.typeName, "__") +
                                 "' implements Step already; a type steps one way");
            }
        }

        registerImplMembers(errors, secondSteps);
        registerContracts(errors);

        // `react func` marks a reactive owner.
        for (const TopLevel& item : program.items) {
            if (const TopLevelFunc* f = as<TopLevelFunc>(item); f && f->decl.isReactive) table.markFunctionReactive(f->decl.name);
        }
        for (const TopLevel& item : program.items) {
            const TopLevelImpl* impl = as<TopLevelImpl>(item);
            if (!impl) continue;
            for (const FuncDecl& method : impl->methods) {
                if (method.isReactive) table.markFunctionReactive(impl->typeName + "_" + method.name);
            }
        }

        validateImplContracts(errors, secondSteps);
        table.nameStaticsOfAliases();

        deriveOwnershipCapabilities();
        for (const std::string& e : checkSpecRequirements()) errors.push_back(e);
        for (const std::string& e : DecoratorResolver::resolve(arena, program, table)) errors.push_back(e);
        return errors;
    }

    void registerImplMembers(std::vector<std::string>& errors, const std::unordered_set<std::string>& secondSteps) {
        const OrderedSet<std::string>& localPackNames = program.localPackNames;
        // A library module's own packs count as local to its own impls.
        std::unordered_set<std::string> packModules;
        for (const TopLevel& item : program.items) {
            if (const TopLevelPack* pack = as<TopLevelPack>(item)) {
                packModules.insert(pack->name + '\x1f' + (pack->declaringModule ? "1" + *pack->declaringModule : "0"));
            }
        }
        for (const TopLevel& entry : program.items) {
            const TopLevelImpl* itemPtr = as<TopLevelImpl>(entry);
            if (!itemPtr) continue;
            const TopLevelImpl& item = *itemPtr;
            if (isSecondStep(entry, secondSteps)) continue;
            const StructType* structType = table.lookupStruct(item.typeName);
            if (item.isPackImpl && !localPackNames.contains(item.typeName) &&
                (!item.declaringModule || !packModules.count(item.typeName + '\x1f' + "1" + *item.declaringModule))) {
                errors.push_back("line " + str(item.line) + ": 'impl pack " + item.typeName +
                                 "' is only allowed in the file that declares pack " + item.typeName);
                continue;
            }
            TypeParams implTypeParams;
            if (structType) implTypeParams = setOf(structType->typeParams);
            std::vector<std::string> methodNames;
            for (const FuncDecl& m : item.methods) methodNames.push_back(m.name);
            bool overloadedCtors = ctorCount(methodNames) > 1;
            for (const FuncDecl& method : item.methods) {
                // A method may introduce type parameters of its own.
                TypeParams tpSet = implTypeParams;
                for (const std::string& p : method.typeParams) tpSet.add(p);
                std::string mangled = memberSymbol(item.typeName, method, overloadedCtors);
                guarded(method.line, errors, [&] { registerMember(item, method, mangled, tpSet, structType, errors); });
            }
        }
    }

    void registerMember(const TopLevelImpl& item, const FuncDecl& method, const std::string& mangled, const TypeParams& tpSet,
                        const StructType* structType, std::vector<std::string>& errors) {
        if (item.isExtension && structType && method.receiverModifier == ParamModifier::EXCLUSIVE) {
            bool exposed = std::any_of(structType->fields.begin(), structType->fields.end(), [](const StructField& f) {
                return f.visibility == Visibility{} && !startsWith(f.name, "_");
            });
            if (!exposed) {
                errors.push_back("line " + str(method.line) + ": pack '" + item.typeName + "' has no exposed fields, so extension '" + method.name +
                                 "' cannot take an exclusive receiver ('!.')");
                return;
            }
        }
        // The receiver: the declaration applied to its own parameters, or a tuple specialization's tuple.
        std::vector<std::string> declaredParams;
        if (const StructType* s = table.lookupStruct(item.typeName)) declaredParams = s->typeParams;
        TypeRef selfRef;
        if (const std::vector<TypeRef>* tupleShape = program.tupleShapes.get(item.typeName)) {
            selfRef = make(arena, TypeRefTuple{*tupleShape});
        } else if (declaredParams.empty()) {
            selfRef = namedRef(item.typeName);
        } else {
            std::vector<TypeRef> args;
            for (const std::string& p : declaredParams) args.push_back(namedRef(p));
            selfRef = namedRef(item.typeName, std::move(args));
        }
        IrType selfType = resolveType(selfRef, setOf(declaredParams));
        Params params;
        params.emplace_back(method.receiverName, selfType);
        for (const Param& p : method.params) params.emplace_back(p.name, resolveType(p.type, tpSet));
        IrType returnType;
        if (method.returnType.isExplicit()) {
            returnType = resolveType(method.returnType.ref, tpSet);
        } else if (method.name == "oper#") {
            // `oper#` (hash) is ULong by contract.
            returnType = IrTypes::ulongType();
        } else {
            returnType = specMemberReturnType(item, method);
            if (!returnType) returnType = undeclaredReturnType(method, params);
        }
        // How a spec member is called is part of its contract, not of the implementation.
        std::optional<MemberCallStyle> declaredStyle;
        if (item.traitName) {
            if (const TopLevelSpec* spec = specNamed(*item.traitName)) {
                for (const FuncDecl& m : spec->methods) {
                    if (m.name == substringBefore(method.name, "@")) {
                        declaredStyle = m.memberCallStyle;
                        break;
                    }
                }
            }
        }
        if (!item.isBridge) {
            FunctionSymbol symbol;
            symbol.name = mangled;
            symbol.params = params;
            symbol.returnType = returnType;
            symbol.isInline = method.isInline;
            symbol.typeParams = method.typeParams;
            symbol.paramNames = namesOf(params);
            symbol.defaults = defaultsOf(method.params, 1);
            symbol.visibility = method.visibility;
            symbol.memberCallStyle = declaredStyle.value_or(method.memberCallStyle);
            symbol.returnTypeRef = method.returnType.ref;
            symbol.directReturn = directReturn(method);
            symbol.paramTypeRefs.push_back(selfRef);
            for (const Param& p : method.params) symbol.paramTypeRefs.push_back(p.type);
            symbol.whereClause = method.whereClause;
            symbol.isBodyless = method.body.empty();
            symbol.contextualParams = method.contextualParams;
            // `self` is parameter 0, so the receiver's borrow sits there and each written one to the right.
            auto receiverIndices = [&](ParamModifier modifier) {
                OrderedSet<int32_t> out;
                if (method.declaresReceiver && method.receiverModifier == modifier) out.add(0);
                for (size_t i = 0; i < method.params.size(); i++) {
                    if (method.params[i].modifier == modifier) out.add((int32_t)i + 1);
                }
                return out;
            };
            symbol.exclusiveParams = receiverIndices(ParamModifier::EXCLUSIVE);
            symbol.sharedParams = receiverIndices(ParamModifier::SHARED);
            symbol.returnedParams = returned(method.params, 1);
            symbol.isVariadic = method.name == "ctor" && !method.params.empty() && method.params.back().variadic;
            table.defineFunction(std::move(symbol));
        }
        // A member that wrote no receiver belongs to the type.
        if (!method.declaresReceiver && item.traitName) return;
        table.defineMethod(item.typeName, method.name, mangled);
        // `func into[…]: T use as "to${T.typeName}"` - a second, call-site name for the member.
        if (item.traitName) {
            if (const TopLevelSpec* spec = specNamed(*item.traitName)) {
                for (const FuncDecl& declared : spec->methods) {
                    if (declared.name != substringBefore(method.name, "@")) continue;
                    if (declared.memberCallStyle == MemberCallStyle::PROPERTY && !item.traitArgs.empty()) {
                        table.defineMethod(item.typeName, declared.name + "@" + toString(item.traitArgs.front()), mangled);
                    }
                    if (declared.useAsTemplate) {
                        std::string alias = UseAsTemplate::expand(*declared.useAsTemplate, spec->typeParams, item.traitArgs);
                        if (!alias.empty() && alias != method.name) table.defineMethod(item.typeName, alias, mangled);
                    }
                    break;
                }
            }
        }
        // A declared `ctor` also gets a factory per arity it can be called at.
        if (method.name == "ctor" && !method.params.empty() && !item.isBridge) {
            size_t contextual = (size_t)std::max(0, method.contextualParams);
            size_t arity = method.params.size() > contextual ? method.params.size() - contextual : 0;
            TypeRef declaredRef = method.returnType.ref;
            const TypeRefFailable* failsOnly = as<TypeRefFailable>(declaredRef);
            if (failsOnly) {
                const TypeRefNamed* ok = as<TypeRefNamed>(failsOnly->ok);
                if (!(ok && ok->name == "Unit" && ok->synthesized)) failsOnly = nullptr;
            }
            IrType yields = failsOnly ? selfType : (declaredRef ? IrTypes::resolve(arena, declaredRef) : selfType);
            TypeRef yieldsRef = failsOnly ? TypeRef(makeFailable(arena, selfRef, failsOnly->errSets)) : (declaredRef ? declaredRef : selfRef);
            FunctionSymbol symbol;
            symbol.name = ctorFactorySymbol(item.typeName, (int)arity, method.isRepeated);
            symbol.params = Params(params.begin() + 1, params.end());
            symbol.returnType = yields;
            symbol.isInline = false;
            symbol.isVariadic = method.params.back().variadic;
            symbol.returnTypeRef = yieldsRef;
            for (const Param& p : method.params) symbol.paramTypeRefs.push_back(p.type);
            symbol.whereClause = method.whereClause;
            symbol.visibility = method.visibility;
            symbol.contextualParams = method.contextualParams;
            symbol.isReactive = method.isReactive;
            symbol.exclusiveParams = indicesWith(method.params, ParamModifier::EXCLUSIVE);
            symbol.sharedParams = indicesWith(method.params, ParamModifier::SHARED);
            symbol.returnedParams = returned(method.params, 0);
            for (const Param& p : method.params) symbol.paramNames.push_back(p.name);
            symbol.defaults = defaultsOf(method.params, 0);
            table.defineFunction(std::move(symbol));
        }
    }

    void registerContracts(std::vector<std::string>& errors) {
        // Specs before decorators, so bindings support forward references.
        std::unordered_set<std::string> contractNames;
        for (const TopLevel& entry : program.items) {
            const TopLevelSpec* item = as<TopLevelSpec>(entry);
            if (!item) continue;
            if (!contractNames.insert(item->name).second) {
                errors.push_back("line " + str(item->line) + ": duplicate spec or decorator '" + item->name + "'");
                continue;
            }
            TypeParams tpSet = setOf(item->typeParams);
            // A member's own type parameters are as erased as the spec's.
            auto memberParams = [&](const FuncDecl& m) {
                TypeParams params = tpSet;
                for (const std::string& p : m.typeParams) params.add(p);
                return params;
            };
            OrderedMap<std::string, IrType> ownPropTypes;
            for (const FuncDecl& m : item->methods) {
                if (m.returnType.isExplicit()) ownPropTypes.set(m.name, IrTypes::resolve(arena, m.returnType.ref, memberParams(m)));
            }
            OrderedMap<std::string, SpecMethodSig> ownMethodSigs;
            for (const FuncDecl& m : item->methods) {
                SpecMethodSig sig;
                const TypeParams params = memberParams(m);
                sig.returnType = m.returnType.isExplicit() ? IrTypes::resolve(arena, m.returnType.ref, params) : IrTypes::unit();
                for (const Param& p : m.params) sig.paramTypes.push_back(IrTypes::resolve(arena, p.type, params));
                // The return type is built first: keep the parameters' order after it.
                sig.isProperty = m.memberCallStyle == MemberCallStyle::PROPERTY;
                for (const Param& p : m.params) sig.paramTypeRefs.push_back(p.type);
                sig.returnTypeRef = m.returnType.ref;
                sig.owner = item->name;
                if (m.declaresReceiver) sig.receiver = m.receiverModifier;
                sig.typeParams = m.typeParams;
                sig.whereClause = m.whereClause;
                sig.exclusiveParams = indicesWith(m.params, ParamModifier::EXCLUSIVE);
                for (int32_t i : returned(m.params, 0)) sig.exclusiveParams.add(i);
                ownMethodSigs.set(m.name, std::move(sig));
            }
            // Spec inheritance: only own members plus the parent names.
            std::vector<std::string> parentNames;
            for (const TypeRef& p : item->parents) {
                if (const TypeRefNamed* n = as<TypeRefNamed>(p)) parentNames.push_back(n->name);
            }
            std::vector<std::string> requiredSpecs;
            for (const TypeRef& r : item->requires_) {
                if (const TypeRefNamed* n = as<TypeRefNamed>(r)) requiredSpecs.push_back(n->name);
            }
            // A member with a body is provided: an implementation that does not write it inherits it.
            std::vector<std::string> methodNames;
            for (const FuncDecl& m : item->methods) {
                if (m.body.empty()) methodNames.push_back(m.name);
            }
            table.defineSpec(item->name, methodNames, item->callback, item->typeParams, ownPropTypes, ownMethodSigs, parentNames,
                             requiredSpecs, item->isBridge, item->parents, item->typeDefaults);
        }
        for (const TopLevel& entry : program.items) {
            const TopLevelDeco* item = as<TopLevelDeco>(entry);
            if (!item) continue;
            if (!contractNames.insert(item->name).second) {
                errors.push_back("line " + str(item->line) + ": duplicate spec or decorator '" + item->name + "'");
            } else {
                table.defineDecorator(item->name, item->targets, item->bindings, item->isBridge);
            }
        }
    }

    const Expr ownerClauseOf(const std::string& typeName) {
        for (const TopLevel& declared : program.items) {
            const TopLevelPack* pack = as<TopLevelPack>(declared);
            if (pack && pack->name == typeName && pack->whereClause) return pack->whereClause;
        }
        return Expr{};
    }

    /** Whether [spec] or one it extends has the operator [written] implements: `-a` and `a - b` are two. */
    bool declaresOperator(const std::string& spec, const FuncDecl& written) {
        // A cast is what `castValue` is called by, and its spec says so.
        if (startsWith(written.name, "oper as")) return true;
        std::string symbol = Operators::written(written.name);
        for (const std::string& name : table.specAndAncestors(spec)) {
            const TopLevelSpec* declared = specNamed(name);
            if (!declared) continue;
            for (const FuncDecl& m : declared->methods) {
                if (m.name == symbol && m.params.empty() == written.params.empty()) return true;
            }
        }
        return false;
    }

    void validateImplContracts(std::vector<std::string>& errors, const std::unordered_set<std::string>& secondSteps) {
        OrderedMap<std::string, std::string> familyResults;
        for (const TopLevel& entry : program.items) {
            const TopLevelImpl* itemPtr = as<TopLevelImpl>(entry);
            if (!itemPtr) continue;
            const TopLevelImpl& item = *itemPtr;
            if (isSecondStep(entry, secondSteps)) continue;
            if (!item.traitName) {
                for (const FuncDecl& m : item.methods) {
                    if (Operators::isMember(m.name)) errors.push_back("line " + str(m.line) + ": " + Operators::misplaced(m.name, item.typeName, false));
                }
                continue;
            }
            const std::string& traitName = *item.traitName;
            if (!item.hasBody && !item.isDerived) {
                errors.push_back("line " + str(item.line) + ": manual implementation 'impl " + traitName + " for " + item.typeName +
                                 "' requires a body; add '{ ... }' or request generation with 'derive " + traitName + " for " +
                                 item.typeName + "'");
                continue;
            }
            const SpecSymbol* contract = table.lookupSpec(traitName);
            if (!contract) {
                errors.push_back("line " + str(item.line) + ": unknown spec or decorator '" + traitName + "'");
                continue;
            }
            for (const FuncDecl& m : item.methods) {
                if (Operators::isMember(m.name) && !declaresOperator(traitName, m)) {
                    errors.push_back("line " + str(m.line) + ": " + Operators::foreign(m.name, traitName, item.typeName));
                }
            }
            // Decorator impls are validated and expanded by DecoratorResolver.
            if (contract->isDecorator || item.continues) continue;
            if (contains(item.typeName, '.')) {
                errors.push_back("line " + str(item.line) + ": member and wildcard implementation targets are only allowed for decorators");
                continue;
            }
            if (!item.decoratorArgs.empty() || !item.decoratorNamedArgs.empty()) {
                errors.push_back("line " + str(item.line) + ": implementation values are only allowed for decorators; '" + traitName + "' is a spec");
                continue;
            }
            std::unordered_set<std::string> provided;
            for (const FuncDecl& m : item.methods) provided.insert(substringBefore(m.name, "@"));
            const TopLevelSpec* specDeclaration = specNamed(traitName);
            std::vector<std::string> required = contract->callback
                                                    ? std::vector<std::string>{callbackTraitMethodName(traitName, item.traitArgs, contract->callback)}
                                                    : contract->methodNames;
            auto specMember = [&](const std::string& name) -> const FuncDecl* {
                if (!specDeclaration) return nullptr;
                for (const FuncDecl& m : specDeclaration->methods) {
                    if (m.name == name) return &m;
                }
                return nullptr;
            };
            auto writtenMember = [&](const std::string& name) -> const FuncDecl* {
                for (const FuncDecl& m : item.methods) {
                    if (m.name == name || (!Operators::isMember(m.name) && substringBefore(m.name, "@") == name)) return &m;
                }
                return nullptr;
            };
            bool complete = true;
            for (const std::string& req : required) {
                const FuncDecl* requirement = specMember(req);
                std::optional<MemberCallStyle> requirementStyle;
                if (requirement) requirementStyle = requirement->memberCallStyle;
                bool staticRequirement = requirementStyle == MemberCallStyle::STATIC_METHOD || requirementStyle == MemberCallStyle::STATIC_PROPERTY;
                bool supplied = provided.count(req) || (staticRequirement && table.lookupTypeStatic(item.typeName, req));
                // A `bridge spec` member has a default lowering; an operator member is optional.
                if (!supplied && !contract->isBridge && !Operators::isMember(req)) {
                    complete = false;
                    errors.push_back("line " + str(item.line) + ": '" + item.typeName + "' does not implement '" + traitName + "." + req + "'");
                }
                const FuncDecl* written = writtenMember(req);
                if (requirement && !written && Operators::isMember(req)) {
                    for (const FuncDecl& m : item.methods) {
                        if (Operators::written(m.name) != req || m.params.size() != requirement->params.size()) continue;
                        if (std::optional<std::string> e = ownerBoundMismatch(item, *requirement, m, ownerClauseOf(item.typeName), specDeclaration)) {
                            complete = false;
                            errors.push_back(*e);
                        }
                    }
                }
                if (requirement && written) {
                    if (std::optional<std::string> e = receiverMismatch(item, *requirement, *written)) {
                        complete = false;
                        errors.push_back(*e);
                    }
                    if (std::optional<std::string> e = boundMismatch(item, *requirement, *written, ownerClauseOf(item.typeName), specDeclaration)) {
                        complete = false;
                        errors.push_back(*e);
                    }
                }
            }
            // A provided member the implementation replaces may demand no more either.
            if (specDeclaration) {
                for (const FuncDecl& requirement : specDeclaration->methods) {
                    if (requirement.body.empty() || contains(required, requirement.name)) continue;
                    const FuncDecl* written = writtenMember(requirement.name);
                    if (!written) continue;
                    if (std::optional<std::string> e = boundMismatch(item, requirement, *written, ownerClauseOf(item.typeName), specDeclaration)) {
                        complete = false;
                        errors.push_back(*e);
                    }
                }
                if (std::optional<std::string> e = outConflict(item, *specDeclaration, familyResults)) {
                    complete = false;
                    errors.push_back(*e);
                }
            }
            if (complete) {
                TraitConformance conformance;
                conformance.typeName = item.typeName;
                conformance.contractName = traitName;
                // `Arithmetic<Long, promote<Int, Long>>` is `Arithmetic<Long, Long>`.
                for (const TypeRef& arg : item.traitArgs) {
                    conformance.typeArgs.push_back(TypeFunctionEvaluator::resolve(arena, arg, typeFunctions, {}, unorderedOf(setOf(item.typeParams))));
                }
                conformance.isDecorator = contract->isDecorator;
                conformance.implTypeParams = item.typeParams;
                conformance.condition = item.whereClause;
                if (!table.defineConformance(conformance)) {
                    errors.push_back("line " + str(item.line) + ": duplicate implementation of '" + traitName + "' for '" + item.typeName + "'");
                }
            }
        }
    }

    /** The return type a spec already declared for the member [method] satisfies. */
    IrType specMemberReturnType(const TopLevelImpl& item, const FuncDecl& method) {
        if (!item.traitName) return IrType{};
        const TopLevelSpec* spec = specNamed(*item.traitName);
        if (!spec) return IrType{};
        // An operator's name carries its operand (`oper<=>@Version`).
        std::string wanted = substringBefore(method.name, "@");
        for (const FuncDecl& m : spec->methods) {
            if (substringBefore(m.name, "@") != wanted) continue;
            if (!m.returnType.isExplicit()) return IrType{};
            const TypeRefNamed* n = as<TypeRefNamed>(m.returnType.ref);
            // `Self` on the contract is the implementing type here.
            if (n && n->name == "Self") return resolveType(namedRef(item.typeName));
            return resolveType(m.returnType.ref);
        }
        return IrType{};
    }

    std::vector<std::string> checkSpecRequirements() {
        std::vector<std::string> errors;
        for (const TopLevel& entry : program.items) {
            const TopLevelImpl* item = as<TopLevelImpl>(entry);
            if (!item || !item->traitName) continue;
            const SpecSymbol* spec = table.lookupSpec(*item->traitName);
            if (!spec) continue;
            for (const std::string& requirement : spec->requiredSpecs) {
                if (table.conformsTo(item->typeName, requirement)) continue;
                // An alias implements what the type it names does.
                const TypeRef* alias = table.lookupAlias(item->typeName);
                const TypeRefNamed* aliased = alias ? as<TypeRefNamed>(*alias) : nullptr;
                if (aliased && table.conformsTo(aliased->name, requirement)) continue;
                errors.push_back("line " + str(item->line) + ": '" + item->typeName + "' cannot implement '" + *item->traitName +
                                 "' until it also implements '" + requirement + "'");
            }
        }
        return errors;
    }

    void deriveOwnershipCapabilities() {
        static const char* const capabilities[] = {"Clone", "Copy"};
        // `Unit` carries nothing, so std has no `clone` for it to call; copying it is no work at all.
        if (table.conformsTo("Int", "Copy")) {
            TraitConformance nothing;
            nothing.typeName = "Unit";
            nothing.contractName = "Copy";
            table.defineConformance(nothing);
        }
        // A plain `enum` case is a name and nothing else, so it has every capability.
        for (const TopLevel& item : program.items) {
            const TopLevelEnum* e = as<TopLevelEnum>(item);
            if (!e) continue;
            for (const char* capability : capabilities) {
                TraitConformance c;
                c.typeName = e->name;
                c.contractName = capability;
                table.defineConformance(c);
            }
        }
        // A union reinterprets its storage; leave those to an explicit `impl`.
        std::vector<const TopLevelPack*> packs;
        std::vector<const TopLevelSlot*> slots;
        std::unordered_set<std::string> destroyed;
        for (const TopLevel& item : program.items) {
            if (const TopLevelPack* p = as<TopLevelPack>(item); p && !p->isBridge && !p->isUnion) packs.push_back(p);
            if (const TopLevelSlot* s = as<TopLevelSlot>(item)) slots.push_back(s);
        }
        if (packs.empty() && slots.empty()) return;
        // A pack that writes a destructor can still be `Clone`, never `Copy`.
        for (const TopLevel& item : program.items) {
            const TopLevelImpl* impl = as<TopLevelImpl>(item);
            if (!impl) continue;
            for (const FuncDecl& m : impl->methods) {
                if (m.name == "dtor") destroyed.insert(impl->typeName);
            }
        }
        bool changed = true;
        while (changed) {
            changed = false;
            for (const char* capability : capabilities) {
                for (const TopLevelPack* pack : packs) {
                    if (table.conformsTo(pack->name, capability)) continue;
                    if (std::string(capability) == "Copy" && destroyed.count(pack->name)) continue;
                    std::unordered_set<std::string> typeParams(pack->typeParams.begin(), pack->typeParams.end());
                    bool all = std::all_of(pack->fields.begin(), pack->fields.end(),
                                           [&](const PackField& f) { return fieldHasCapability(f.type, capability, typeParams); });
                    if (!all) continue;
                    TraitConformance c;
                    c.typeName = pack->name;
                    c.contractName = capability;
                    if (table.defineConformance(c)) changed = true;
                }
                // A tagged union has a capability exactly when every payload does.
                for (const TopLevelSlot* slot : slots) {
                    if (table.conformsTo(slot->name, capability)) continue;
                    bool all = true;
                    for (const SlotVariant& v : slot->variants) {
                        for (const TypeRef& t : v.payloadTypes) {
                            if (!fieldHasCapability(t, capability, {})) all = false;
                        }
                    }
                    if (!all) continue;
                    TraitConformance c;
                    c.typeName = slot->name;
                    c.contractName = capability;
                    if (table.defineConformance(c)) changed = true;
                }
            }
        }
        findKeptArguments(packs);
    }

    /** Finds [SymbolTable::keptArguments]: a pack keeps what its fields do, and a field's pack its own arguments' values. */
    void findKeptArguments(const std::vector<const TopLevelPack*>& packs) {
        bool changed = true;
        while (changed) {
            changed = false;
            for (const TopLevelPack* pack : packs) {
                if (pack->typeParams.empty() || !table.conformsTo(pack->name, "Copy")) continue;
                std::function<void(const TypeRef&)> keep = [&](const TypeRef& ref) {
                    if (const TypeRefNullable* optional = as<TypeRefNullable>(ref)) return keep(optional->inner);
                    const TypeRefNamed* named = as<TypeRefNamed>(ref);
                    if (!named) return;
                    auto param = std::find(pack->typeParams.begin(), pack->typeParams.end(), named->name);
                    if (param != pack->typeParams.end()) {
                        changed |= table.keptArguments.getOrPut(pack->name, {}).add((int32_t)(param - pack->typeParams.begin()));
                        return;
                    }
                    const OrderedSet<int32_t>* kept = table.keptArguments.get(named->name);
                    if (!kept) return;
                    for (int32_t at : OrderedSet<int32_t>(*kept)) {
                        if (at < (int32_t)named->args.size()) keep(named->args[(size_t)at]);
                    }
                };
                for (const PackField& field : pack->fields) keep(field.type);
            }
        }
    }

    /**
     * Whether [named]'s implementation of [capability] holds for the arguments
     * it is written with. A conditional one (`impl Clone for Box<T: Clone>`)
     * holds where its condition does; arguments naming the pack's own
     * parameters say nothing until instantiation.
     */
    bool conditionHolds(const TypeRefNamed& named, const std::string& capability, const std::unordered_set<std::string>& typeParams) {
        const TraitConformance* conditional = nullptr;
        for (const TraitConformance& c : table.allConformances()) {
            if (c.typeName != named.name || c.contractName != capability) continue;
            if (!c.condition) return true;
            conditional = &c;
        }
        if (!conditional) return true;
        std::function<bool(const TypeRef&)> open = [&](const TypeRef& r) -> bool {
            if (const TypeRefNamed* n = as<TypeRefNamed>(r)) {
                if (typeParams.count(n->name)) return true;
                return std::any_of(n->args.begin(), n->args.end(), open);
            }
            if (const TypeRefNullable* n = as<TypeRefNullable>(r)) return open(n->inner);
            if (const TypeRefArray* a = as<TypeRefArray>(r)) return open(a->element);
            if (const TypeRefReference* b = as<TypeRefReference>(r)) return open(b->inner);
            return false;
        };
        if (std::any_of(named.args.begin(), named.args.end(), open)) return true;
        if (named.args.size() != conditional->implTypeParams.size()) return false;
        ConstraintEvaluator::Outcome outcome = ConstraintEvaluator::evaluate(
            arena, conditional->condition, ConstraintEvaluator::bindingsFor(arena, conditional->implTypeParams, std::nullopt, named.args), &table);
        return outcome.kind == ConstraintEvaluator::Outcome::Kind::Satisfied;
    }

    bool fieldHasCapability(const TypeRef& ref, const std::string& capability, const std::unordered_set<std::string>& typeParams) {
        switch (ref.kind()) {
            // A borrow never blocks a derive - except `Copy` of an exclusive one.
            case TypeRefKind::Reference: return !(capability == "Copy" && cast<TypeRefReference>(ref).kind == RefKind::MUTABLE);
            case TypeRefKind::Nullable: return fieldHasCapability(cast<TypeRefNullable>(ref).inner, capability, typeParams);
            case TypeRefKind::Named: {
                const TypeRefNamed& named = cast<TypeRefNamed>(ref);
                const std::string& name = named.name;
                // A field typed by the pack's own parameter says nothing until instantiation.
                if (typeParams.count(name) || name == "Unit") return true;
                if (table.conformsTo(name, capability)) return conditionHolds(named, capability, typeParams);
                // A field written through an alias (`var at: Vector3`) has what the aliased type has.
                if (named.args.empty()) {
                    if (const TypeRef* alias = table.lookupAlias(name)) return fieldHasCapability(*alias, capability, typeParams);
                }
                // A type this compilation declares and that does not carry the capability blocks it.
                if (table.lookupStruct(name) || table.lookupEnum(name) || table.lookupSlot(name)) return false;
                return capability != "Copy";
            }
            default: return capability != "Copy";
        }
    }

    IrType undeclaredReturnType(const FuncDecl& func, const Params& params) {
        return Operators::isMember(func.name) ? inferReturnType(func, params) : IrTypes::unit();
    }

    /** The return type from return statements; Unit when there are none. */
    IrType inferReturnType(const FuncDecl& func, const Params& params) {
        std::vector<Expr> returnExprs;
        collectReturnExprs(func.body, returnExprs);
        if (returnExprs.empty()) return IrTypes::unit();
        OrderedMap<std::string, IrType> env;
        for (const auto& [name, type] : params) env.set(name, type);
        TypeParams tpSet = setOf(func.typeParams);
        for (const Stmt& stmt : func.body) {
            std::string name;
            const TypeAnnotation* annotation = nullptr;
            Expr init;
            if (const StmtVarDecl* v = as<StmtVarDecl>(stmt)) {
                name = v->name;
                annotation = &v->type;
                init = v->initializer;
            } else if (const StmtFinDecl* f = as<StmtFinDecl>(stmt)) {
                name = f->name;
                annotation = &f->type;
                init = f->initializer;
            } else {
                continue;
            }
            IrType t = annotation->isExplicit() ? IrTypes::resolve(arena, annotation->ref, tpSet) : inferExprType(init, env);
            if (t) env.set(name, t);
        }
        std::vector<IrType> types;
        for (const Expr& e : returnExprs) {
            if (IrType t = inferExprType(e, env)) types.push_back(t);
        }
        if (types.empty()) return IrTypes::unit();
        const IrType& first = types[0];
        if (std::all_of(types.begin(), types.end(), [&](const IrType& t) { return irEquals(t, first); })) return first;
        fail("conflicting return types in function '" + func.name + "'");
    }

    void collectReturnExprs(const std::vector<Stmt>& body, std::vector<Expr>& result) {
        for (const Stmt& stmt : body) {
            switch (stmt.kind()) {
                case StmtKind::Return:
                    if (const Expr& v = cast<StmtReturn>(stmt).value) result.push_back(v);
                    break;
                case StmtKind::If: {
                    const StmtIf& s = cast<StmtIf>(stmt);
                    collectReturnExprs(s.thenBranch, result);
                    if (s.elseBranch) collectReturnExprs(*s.elseBranch, result);
                    break;
                }
                case StmtKind::InlineIf: {
                    const StmtInlineIf& s = cast<StmtInlineIf>(stmt);
                    collectReturnExprs(s.thenBranch, result);
                    if (s.elseBranch) collectReturnExprs(*s.elseBranch, result);
                    break;
                }
                case StmtKind::Scope: collectReturnExprs(cast<StmtScope>(stmt).body, result); break;
                default: break;
            }
        }
    }

    /** `LinkedHashMap<K, V>` as this program names it, or none without the standard library. */
    IrType standardMapNamed(const IrType& key, const IrType& value) {
        for (const std::string& name : table.allStructNames()) {
            if (name == "LinkedHashMap" || endsWith(name, "__LinkedHashMap")) return named(name, {key, value});
        }
        return IrType{};
    }

    /** Simple expression type inference for return-type deduction and globals. */
    IrType inferExprType(const Expr& expr, const OrderedMap<std::string, IrType>& env) {
        switch (expr.kind()) {
            case ExprKind::InCheck: return IrTypes::boolean();
            // A literal states no width: standing alone it is the default.
            case ExprKind::IntLiteral: return IrTypes::defaultInt();
            case ExprKind::DoubleLiteral: return IrTypes::defaultFloat();
            case ExprKind::StringLiteral: return IrTypes::string();
            case ExprKind::BoolLiteral: return IrTypes::boolean();
            case ExprKind::CharLiteral: return IrTypes::charType();
            case ExprKind::Identifier: {
                const IrType* found = env.get(cast<ExprIdentifier>(expr).name);
                return found ? *found : IrType{};
            }
            case ExprKind::Binary: {
                const ExprBinary& b = cast<ExprBinary>(expr);
                switch (b.op) {
                    case TokenType::EQUAL_EQUAL:
                    case TokenType::BANG_EQUAL:
                    case TokenType::LESS:
                    case TokenType::LESS_EQUAL:
                    case TokenType::GREATER:
                    case TokenType::GREATER_EQUAL:
                    case TokenType::AND_AND:
                    case TokenType::OR_OR: return IrTypes::boolean();
                    case TokenType::PLUS: {
                        IrType left = inferExprType(b.left, env);
                        return irIs<IrTypeString>(left) ? IrTypes::string() : left;
                    }
                    case TokenType::STAR: {
                        IrType left = inferExprType(b.left, env);
                        IrType right = inferExprType(b.right, env);
                        return irIs<IrTypeString>(left) || irIs<IrTypeString>(right) ? IrTypes::string() : left;
                    }
                    default: return inferExprType(b.left, env);
                }
            }
            case ExprKind::Unary: {
                const ExprUnary& u = cast<ExprUnary>(expr);
                return u.op == TokenType::BANG ? IrTypes::boolean() : inferExprType(u.operand, env);
            }
            case ExprKind::IncDec: return inferExprType(cast<ExprIncDec>(expr).target, env);
            case ExprKind::Grouping: return inferExprType(cast<ExprGrouping>(expr).expr, env);
            // A struct constructor yields its named type; a known function its declared return type.
            case ExprKind::Call: {
                const ExprCall& c = cast<ExprCall>(expr);
                if (const StructType* s = table.lookupStruct(c.callee)) return named(s->name);
                if (const FunctionSymbol* f = table.lookupFunction(c.callee)) return f->returnType;
                return IrType{};
            }
            // `a..b` is a `Range` of its bounds' type.
            case ExprKind::Range: {
                IrType from = inferExprType(cast<ExprRange>(expr).from, env);
                return from ? named(Intrinsics::RANGE, {from}) : IrType{};
            }
            case ExprKind::ArrayLiteral: {
                const ExprArrayLiteral& a = cast<ExprArrayLiteral>(expr);
                if (a.elements.empty()) return IrType{};
                IrType element = inferExprType(a.elements[0], env);
                return element ? IrType(make(arena, IrTypeArray{element, std::nullopt})) : IrType{};
            }
            case ExprKind::SetLiteral: {
                const ExprSetLiteral& s = cast<ExprSetLiteral>(expr);
                if (s.elements.empty()) return IrType{};
                IrType element = inferExprType(s.elements[0], env);
                return element ? IrType(make(arena, IrTypeSet{element})) : IrType{};
            }
            case ExprKind::MapLit: {
                const ExprMapLit& m = cast<ExprMapLit>(expr);
                if (m.entries.empty()) return IrType{};
                IrType keyType = inferExprType(m.entries[0].first, env);
                IrType valueType = inferExprType(m.entries[0].second, env);
                if (!keyType || !valueType) return IrType{};
                // The standard map, as the resolver builds it; the structural map only without the library.
                if (IrType standard = standardMapNamed(keyType, valueType)) return standard;
                return make(arena, IrTypeMap{keyType, valueType});
            }
            case ExprKind::Member: {
                const ExprMember& m = cast<ExprMember>(expr);
                IrType target = inferExprType(m.target, env);
                const IrTypeNamed* owner = nullptr;
                if (const IrTypePointer* p = irAs<IrTypePointer>(target)) owner = irAs<IrTypeNamed>(p->inner);
                else owner = irAs<IrTypeNamed>(target);
                if (!owner) return IrType{};
                const StructType* s = table.lookupStruct(owner->name);
                const StructField* field = s ? s->field(m.name) : nullptr;
                return field ? field->type : IrType{};
            }
            case ExprKind::MethodCall: {
                const ExprMethodCall& m = cast<ExprMethodCall>(expr);
                const IrTypeNamed* owner = irAs<IrTypeNamed>(inferExprType(m.target, env));
                if (!owner) return IrType{};
                std::optional<std::string> method = table.lookupMethod(owner->name, m.name);
                if (!method) return IrType{};
                const FunctionSymbol* f = table.lookupFunction(*method);
                return f ? f->returnType : IrType{};
            }
            case ExprKind::StringTemplate: return IrTypes::string();
            case ExprKind::TryPropagate: return inferExprType(cast<ExprTryPropagate>(expr).expr, env);
            // The seal governs who may write the field, not what type it holds.
            case ExprKind::Seal: return inferExprType(cast<ExprSeal>(expr).value, env);
            case ExprKind::IfExpr: return inferExprType(cast<ExprIfExpr>(expr).thenExpr, env);
            case ExprKind::NullLiteral: return IrTypes::any();
            default: return IrType{};
        }
    }
};

}  // namespace

std::vector<std::string> collect(Arena& arena, const Program& program, SymbolTable& table) {
    Collector collector{arena, program, table, {}};
    return collector.collect();
}

}  // namespace SymbolCollector
}  // namespace azora
