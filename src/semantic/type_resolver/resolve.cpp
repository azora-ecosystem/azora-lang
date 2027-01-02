// TypeResolver: closure-borrow
// provenance, undefined-symbol reporting, resolve(), signatures, parameter
// defaults, borrow origins, suspension, narrowing, captures and arguments.
#include "semantic/type_resolver.h"

#include "base/collections.h"
#include "base/failure.h"
#include "base/text.h"
#include "frontend/ast_util.h"
#include "frontend/scope_access_rewriter.h"
#include "frontend/test_scopes.h"
#include "ir/mangling.h"
#include "semantic/optional_narrowing.h"
#include "semantic/type_function_evaluator.h"
#include "stdlib/az_stdlib.h"

#include <algorithm>
#include <functional>

namespace azora {

namespace {

template <class T>
void appendAll(std::vector<T>& out, const std::vector<T>& more) {
    out.insert(out.end(), more.begin(), more.end());
}

std::vector<TypeResolver::ClosureBorrow> distinctBorrows(const std::vector<TypeResolver::ClosureBorrow>& items) {
    std::vector<TypeResolver::ClosureBorrow> out;
    for (const auto& b : items) {
        if (std::find(out.begin(), out.end(), b) == out.end()) out.push_back(b);
    }
    return out;
}

/**
 * Why the program's [main], whose parameters resolve to [params], cannot take
 * them, or nothing when it can: `main` takes no parameters, or its
 * command-line arguments as `...args: String`, the text every target hands
 * over.
 */
std::optional<std::string> mainParametersError(const FuncDecl& main, const std::vector<std::pair<std::string, IrType>>& params) {
    if (main.params.empty() && params.empty()) return std::nullopt;
    const Param* first = main.params.size() == 1 && params.size() == 1 ? &main.params.front() : nullptr;
    const IrTypeArray* array =
        first && first->variadic && first->modifier == ParamModifier::NONE ? irAs<IrTypeArray>(params[0].second) : nullptr;
    if (!array) return "'main' takes no parameters, or its command-line arguments as '...args: String'";
    if (irIs<IrTypeString>(array->element)) return std::nullopt;
    return "'main' gets its command-line arguments as text: declare '..." + first->name + ": String', not '..." + first->name + ": " +
           shown(array->element) + "'";
}

}  // namespace

const FuncDecl* TypeResolver::declaredFunction(const std::string& name) {
    if (!program) return nullptr;
    if (functionsByNameOf != program) {
        functionsByName.clear();
        for (const TopLevel& item : program->items) {
            if (const TopLevelFunc* f = as<TopLevelFunc>(item)) functionsByName.emplace(f->decl.name, &f->decl);
        }
        functionsByNameOf = program;
    }
    auto found = functionsByName.find(name);
    return found == functionsByName.end() ? nullptr : found->second;
}

std::vector<TypeResolver::ClosureBorrow> TypeResolver::closureBorrowsOf(const VariableSymbol* symbol) {
    if (!symbol) return {};
    auto found = closureBorrows.find(symbol);
    return found == closureBorrows.end() ? std::vector<ClosureBorrow>{} : found->second;
}

void TypeResolver::keepClosure(const Expr& target, const Expr& value) {
    std::optional<std::string> root = borrowRoot(target);
    const VariableSymbol* holder = root ? table.lookupVariable(*root) : nullptr;
    if (!holder) return;
    rememberClosureBorrows(holder, value, true);
}

void TypeResolver::rememberClosureBorrows(const VariableSymbol* symbol, const Expr& value, bool merge /*= false*/) {
    if (!symbol) return;
    std::vector<ClosureBorrow> found = escapingBorrows(value);
    std::optional<int32_t> targetScope = table.variableScopeIndex(symbol->name);
    if (targetScope) {
        bool outlives = std::any_of(found.begin(), found.end(), [&](const ClosureBorrow& borrow) {
            return borrow.mode && table.variableScopeIndex(borrow.source).value_or(*targetScope) > *targetScope;
        });
        if (outlives) checkEscapingValue(value, "is stored in a binding that outlives its captured scope");
    }
    std::vector<ClosureBorrow> previous = merge ? closureBorrowsOf(symbol) : std::vector<ClosureBorrow>{};
    appendAll(previous, found);
    closureBorrows[symbol] = distinctBorrows(previous);
}

std::vector<TypeResolver::ClosureBorrow> TypeResolver::escapingBorrows(const Expr& value) {
    auto all = [&](const std::vector<Expr>& values) {
        std::vector<ClosureBorrow> out;
        for (const Expr& v : values) appendAll(out, escapingBorrows(v));
        return out;
    };
    switch (value.kind()) {
        case ExprKind::Lambda: {
            const ExprLambda& lambda = cast<ExprLambda>(value);
            std::vector<ClosureBorrow> out;
            for (const auto& [source, mode] : table.lookupLambdaCaptures(lambda)) {
                int32_t line = lambda.line;
                for (const Capture& c : lambda.captures) {
                    if (c.source == source) {
                        line = c.line;
                        break;
                    }
                }
                if (mode == CaptureMode::SHARED || mode == CaptureMode::MUTABLE) {
                    out.push_back({source, mode, line});
                } else {
                    appendAll(out, closureBorrowsOf(table.lookupVariable(source)));
                }
            }
            return out;
        }
        case ExprKind::Identifier: return closureBorrowsOf(table.lookupVariable(cast<ExprIdentifier>(value).name));
        case ExprKind::Grouping: return escapingBorrows(cast<ExprGrouping>(value).expr);
        case ExprKind::Isolated: return escapingBorrows(cast<ExprIsolated>(value).value);
        case ExprKind::Cast: return escapingBorrows(cast<ExprCast>(value).expr);
        case ExprKind::NamedArg: return escapingBorrows(cast<ExprNamedArg>(value).value);
        case ExprKind::IfExpr: {
            std::vector<ClosureBorrow> out = escapingBorrows(cast<ExprIfExpr>(value).thenExpr);
            appendAll(out, escapingBorrows(cast<ExprIfExpr>(value).elseExpr));
            return out;
        }
        case ExprKind::Member: return escapingBorrows(cast<ExprMember>(value).target);
        case ExprKind::Index: return escapingBorrows(cast<ExprIndex>(value).target);
        case ExprKind::ArrayLiteral: return all(cast<ExprArrayLiteral>(value).elements);
        case ExprKind::SetLiteral: return all(cast<ExprSetLiteral>(value).elements);
        case ExprKind::InferredMember: {
            const ExprInferredMember& m = cast<ExprInferredMember>(value);
            return m.ctorArgs ? all(*m.ctorArgs) : std::vector<ClosureBorrow>{};
        }
        case ExprKind::Call: {
            const ExprCall& call = cast<ExprCall>(value);
            const StructType* structType = table.lookupStruct(call.callee);
            const FunctionSymbol* probe = nullptr;
            if (structType) {
                int n = (int)call.args.size();
                for (int arity = n; arity <= n + 8 && !probe; arity++) probe = table.lookupFunction(ctorFactorySymbol(call.callee, arity));
                for (int arity = n; arity >= 1 && !probe; arity--) {
                    const FunctionSymbol* f = table.lookupFunction(ctorFactorySymbol(call.callee, arity));
                    if (f && f->isVariadic) probe = f;
                }
            }
            const FunctionSymbol* factory = nullptr;
            if (probe) {
                const FunctionSymbol* exact =
                    table.lookupFunction(ctorFactorySymbol(call.callee, (int)probe->params.size() - probe->contextualParams));
                factory = exact ? exact : probe;
                size_t contextual = (size_t)std::max(0, factory->contextualParams);
                for (size_t i = 0; i < contextual && i < factory->params.size(); i++) {
                    const IrType& t = factory->params[i].second;
                    bool supplied = std::any_of(contextualValues.begin(), contextualValues.end(), [&](const ContextFrame& frame) {
                        return std::any_of(frame.values.begin(), frame.values.end(),
                                           [&](const std::pair<Expr, IrType>& v) { return irEquals(v.second, t); });
                    });
                    if (!supplied) {
                        factory = nullptr;
                        break;
                    }
                }
            }
            const FunctionSymbol* function = factory ? factory : table.lookupFunction(call.callee);
            if ((structType && !factory) || call.callee == "tuple" || call.callee == "var") return all(call.args);
            if (function && mayStoreClosure(function->returnType)) {
                std::vector<Expr> arguments;
                if (factory) {
                    if (std::optional<std::vector<Expr>> bound = bindCtorArguments(call, *factory)) arguments = *bound;
                } else {
                    arguments = call.args;
                }
                std::vector<ClosureBorrow> out;
                for (size_t index = 0; index < arguments.size(); index++) {
                    const Expr& argument = arguments[index];
                    size_t at = index + (size_t)std::max(0, function->contextualParams);
                    const IrType* expected = at < function->params.size() ? &function->params[at].second : nullptr;
                    // A non-escaping callback may be invoked synchronously to produce data.
                    const IrTypeFunction* callable = expected ? irAs<IrTypeFunction>(*expected) : nullptr;
                    if (!argument || (callable && !callable->isEscaping)) continue;
                    appendAll(out, escapingBorrows(argument));
                }
                return out;
            }
            return {};
        }
        default: return {};
    }
}

bool TypeResolver::mayStoreClosure(const IrType& type) {
    switch (type.kind()) {
        case IrTypeKind::Function:
        case IrTypeKind::Named:
        case IrTypeKind::Array:
        case IrTypeKind::Map:
        case IrTypeKind::Set:
        case IrTypeKind::Tuple:
        case IrTypeKind::Variant:
        case IrTypeKind::Any: return true;
        case IrTypeKind::Nullable: return mayStoreClosure(irCast<IrTypeNullable>(type).inner);
        default: return false;
    }
}

void TypeResolver::checkEscapingValue(const Expr& value, const std::string& what) {
    for (const ClosureBorrow& borrow : distinctBorrows(escapingBorrows(value))) {
        if (!borrow.mode) {
            errors.push_back("line " + str(lineOf(value)) + ": non-escaping callable '" + borrow.source + "' " + what +
                             "; declare its parameter as escaping");
        } else {
            errors.push_back("line " + str(borrow.line) + ": this closure " + what + " while borrowing '" + borrow.source + "' through '" +
                             spelling(*borrow.mode) + "', which does not outlive it; write '[" + borrow.source + ".clone()]' or '[take " +
                             borrow.source + "]'");
        }
    }
}

void TypeResolver::reportUndefined(const std::string& internalName, SemanticSymbolNamespace namespace_, int32_t line, int32_t column,
                                   int32_t length) {
    if (!requireTestCaller(internalName, line)) return;
    std::string sourceName = sourceSymbol(internalName);
    std::string kind = namespace_ == SemanticSymbolNamespace::FUNCTION ? "function" : "variable";
    std::string message = "line " + str(line) + ": undefined " + kind + " '" + sourceName + "'";
    errors.push_back(message);
    SemanticUnresolvedSymbol symbol;
    symbol.internalName = internalName;
    symbol.sourceName = sourceName;
    symbol.namespace_ = namespace_;
    symbol.line = line;
    symbol.column = column;
    symbol.length = length > 0 ? length : u16len(sourceName);
    symbol.renderedMessage = message;
    if (const std::vector<std::string>* alternatives = scopeMembers.get(sourceName)) symbol.scopeAlternatives = *alternatives;
    unresolved.push_back(std::move(symbol));
}

OrderedMap<std::string, std::vector<std::string>> TypeResolver::collectScopeMembers(const Program& source) {
    OrderedMap<std::string, std::vector<std::string>> out;
    for (const TopLevel& item : source.items) {
        std::optional<std::string> mangled;
        if (const TopLevelFunc* f = as<TopLevelFunc>(item)) mangled = f->decl.name;
        else if (const TopLevelFinDecl* v = as<TopLevelFinDecl>(item)) mangled = v->name;
        else if (const TopLevelLetDecl* v = as<TopLevelLetDecl>(item)) mangled = v->name;
        else if (const TopLevelVarDecl* v = as<TopLevelVarDecl>(item)) mangled = v->name;
        if (!mangled || source.injectedNames.contains(*mangled)) continue;
        std::optional<std::string> scope = scopePrefix(*mangled);
        if (!scope) continue;
        if (table.lookupStruct(*scope) || table.lookupEnum(*scope) || table.lookupSpec(*scope)) continue;
        std::optional<std::string> spelling = scopeQualifiedSpelling(*mangled);
        if (!spelling) continue;
        out.getOrPut(substringAfterLast(*spelling, "::"), {}).push_back(*spelling);
    }
    return out;
}

std::vector<std::string> TypeResolver::resolve(const Program& source) {
    table.semanticFacts.reset();
    stableArraySizes.clear();
    closureBorrows.clear();
    program = &source;
    runs = std::any_of(source.items.begin(), source.items.end(), [](const TopLevel& item) {
        const TopLevelFunc* function = as<TopLevelFunc>(item);
        return is<TopLevelTest>(item) || (function && function->decl.name == "main");
    });
    for (const std::string& cycle : table.definitions.cycles(arena, source)) errors.push_back(cycle);
    table.stability.attach(source);
    scopeMembers = collectScopeMembers(source);
    tupleTemplateMembers.clear();
    for (const TopLevelImpl* impl : source.tupleTemplates) {
        for (const FuncDecl& m : impl->methods) tupleTemplateMembers.insert(m.name);
    }
    typePropertyNames.clear();
    for (const TypeFunctionDecl& d : source.typeFunctions) {
        if (!contains(typePropertyNames, d.name)) typePropertyNames.push_back(d.name);
    }
    packModules.clear();
    for (const TopLevel& item : source.items) {
        if (const TopLevelPack* pack = as<TopLevelPack>(item)) packModules[pack->name] = pack->declaringModule;
    }
    for (const TopLevel& item : source.items) {
        const TopLevelEnum* e = as<TopLevelEnum>(item);
        if (e && e->valueType) checkEnumValues(*e);
    }
    // A typed top-level value supplies the same expected-value context as a local binding.
    for (const TopLevel& item : source.items) {
        TypeRef annotation;
        Expr initializer;
        int32_t line = 0;
        std::string name;
        if (const TopLevelFinDecl* v = as<TopLevelFinDecl>(item)) {
            annotation = v->type, initializer = v->initializer, line = v->line, name = v->name;
        } else if (const TopLevelVarDecl* v = as<TopLevelVarDecl>(item)) {
            annotation = v->type, initializer = v->initializer, line = v->line, name = v->name;
        } else if (const TopLevelLetDecl* v = as<TopLevelLetDecl>(item)) {
            annotation = v->type, initializer = v->initializer, line = v->line, name = v->name;
        } else {
            continue;
        }
        size_t start = errors.size();
        StabilityRecorder::Owner stabilityOwner;
        if (const TopLevelFinDecl* v = as<TopLevelFinDecl>(item)) {
            stabilityOwner = table.stability.enterValue(v->name, v->annotations);
        } else if (const TopLevelVarDecl* v = as<TopLevelVarDecl>(item)) {
            stabilityOwner = table.stability.enterValue(v->name, v->annotations);
        } else if (const TopLevelLetDecl* v = as<TopLevelLetDecl>(item)) {
            stabilityOwner = table.stability.enterValue(v->name, v->annotations);
        }
        IrType declared = annotation ? tryResolveType(annotation, line) : IrType{};
        seedExpectedValue(initializer, declared);
        auto savedParams = expectedLambdaParamTypes;
        auto savedReceivers = expectedLambdaReceiverTypes;
        IrType savedCallable = expectedLambdaCallable;
        if (is<ExprLambda>(initializer)) {
            if (const IrTypeFunction* f = irAs<IrTypeFunction>(declared)) {
                expectedLambdaParamTypes = f->params;
                expectedLambdaReceiverTypes = f->receivers;
                expectedLambdaCallable = declared;
            }
        }
        IrType actual;
        asDeclared(name, [&] { actual = resolveExpr(initializer); });
        rememberClosureBorrows(table.lookupVariable(name), initializer);
        checkEscapingValue(initializer, "is stored in global storage");
        if (actual) checkIntegerLiteral(initializer, declared ? declared : actual);
        expectedLambdaParamTypes = savedParams;
        expectedLambdaReceiverTypes = savedReceivers;
        expectedLambdaCallable = savedCallable;
        if (declared && actual && !isCompatible(declared, adoptLiteralType(initializer, actual, declared))) {
            errors.push_back("line " + str(line) + ": global initializer expects " + shown(declared) + ", got " + shown(actual));
        }
        if (is<TopLevelFinDecl>(item)) {
            if (irIs<IrTypeArray>(actual)) {
                if (const VariableSymbol* variable = table.lookupVariable(name)) rememberArraySize(*variable, initializer, actual);
            }
        }
        for (size_t i = start; i < errors.size(); ++i) errorOwners.emplace(i, name);
        table.stability.leave(std::move(stabilityOwner));
    }
    for (const TopLevel& item : source.items) {
        const TopLevelBridge* bridge = as<TopLevelBridge>(item);
        if (!bridge) continue;
        for (const BridgeValue& value : bridge->values) {
            IrType declared = tryResolveType(value.type, value.line);
            if (!declared) continue;
            seedExpectedValue(value.initializer, declared);
            IrType actual = resolveExpr(value.initializer);
            if (!actual) continue;
            if (!isCompatible(declared, actual)) {
                errors.push_back("line " + str(value.line) + ": bridge value '" + value.name + "' has type " + shown(declared) +
                                 " but initializer is " + shown(actual));
            }
        }
    }
    // An entry of a graph answers for a spec its pack implements.
    std::unordered_set<std::string> misbound;
    for (const auto& [name, definitions] : table.definitions.byName) {
        for (const Definition& definition : definitions) {
            if (definition.type == name || !table.lookupStruct(definition.type)) continue;
            if (table.lookupSpec(name) && isCompatible(make(arena, IrTypeNamed{name}), make(arena, IrTypeNamed{definition.type}))) continue;
            misbound.insert(definition.builder);
            errors.push_back("line " + str(definition.line) + ": '" + sourceSymbol(definition.type) + "' cannot answer 'inject " + sourceSymbol(name) + "' - " +
                             (table.lookupSpec(name) ? "it does not implement '" + sourceSymbol(name) + "'" : "'" + sourceSymbol(name) + "' is not a spec"));
        }
    }
    for (const TopLevel& item : source.items) {
        if (const TopLevelFunc* f = as<TopLevelFunc>(item)) {
            if (misbound.count(f->decl.name)) continue;
            StabilityRecorder::Owner stabilityOwner = table.stability.enterFunction(f->decl);
            asDeclared(f->decl.name, [&] { resolveFunction(f->decl); });
            table.stability.leave(std::move(stabilityOwner));
        }
    }
    // Resolve test bodies
    for (const TopLevel& item : source.items) {
        const TopLevelTest* test = as<TopLevelTest>(item);
        if (!test) continue;
        StabilityRecorder::Owner stabilityOwner = table.stability.enterTest(*test);
        table.pushScope();
        bool savedTestContext = testContext;
        testContext = true;
        for (const Stmt& stmt : test->body) resolveStmt(stmt, IrTypes::unit());
        activeBorrows.clear();
        held = {};
        testContext = savedTestContext;
        table.popScope();
        table.stability.leave(std::move(stabilityOwner));
    }
    // Pack defaults are executable expressions too.
    for (const TopLevel& item : source.items) {
        const TopLevelPack* pack = as<TopLevelPack>(item);
        if (!pack) continue;
        const StructType* structType = table.lookupStruct(pack->name);
        if (!structType) continue;
        size_t start = errors.size();
        StabilityRecorder::Owner stabilityOwner = table.stability.enterType(pack->name, pack->annotations);
        table.pushScope();
        // A default may be written in terms of the fields before it.
        for (size_t i = 0; i < pack->fields.size(); i++) {
            if (i > 0) {
                VariableSymbol symbol;
                symbol.name = pack->fields[i - 1].name;
                symbol.type = at(structType->fields, (int64_t)i - 1).type;
                symbol.mutable_ = false;
                table.defineVariable(std::move(symbol));
            }
            const Expr& initializer = pack->fields[i].default_;
            if (!initializer) continue;
            IrType declared = at(structType->fields, (int64_t)i).type;
            auto savedParams = expectedLambdaParamTypes;
            auto savedReceivers = expectedLambdaReceiverTypes;
            IrType savedCallable = expectedLambdaCallable;
            if (is<ExprLambda>(initializer)) {
                if (const IrTypeFunction* f = irAs<IrTypeFunction>(declared)) {
                    expectedLambdaParamTypes = f->params;
                    expectedLambdaReceiverTypes = f->receivers;
                    expectedLambdaCallable = declared;
                }
            }
            bool savedDeclares = std::exchange(table.declaresDefaults, true);
            seedExpectedValue(initializer, declared);
            IrType actual;
            asDeclared(pack->name, [&] { actual = resolveExpr(initializer); });
            table.declaresDefaults = savedDeclares;
            expectedLambdaParamTypes = savedParams;
            expectedLambdaReceiverTypes = savedReceivers;
            expectedLambdaCallable = savedCallable;
            if (actual && !isCompatible(declared, adoptLiteralType(initializer, actual, declared))) {
                errors.push_back("line " + str(pack->line) + ": default for '" + pack->name + "." + pack->fields[i].name + "' expects " +
                                 shown(declared) + ", got " + shown(actual));
            } else if (actual && !lentOrNone(pack->fields[i].type)) {
                // Each pack that leaves the field out owns what it starts with.
                checkByValueTransfer(initializer, declared, lineOf(initializer), true);
            }
        }
        table.popScope();
        for (size_t i = start; i < errors.size(); ++i) errorOwners.emplace(i, pack->name);
        table.stability.leave(std::move(stabilityOwner));
    }
    for (const TopLevel& item : source.items) {
        const TopLevelDeco* deco = as<TopLevelDeco>(item);
        if (!deco) continue;
        const StructType* structType = table.lookupStruct(deco->name);
        if (!structType) continue;
        StabilityRecorder::Owner stabilityOwner = table.stability.enterType(deco->name, deco->annotations);
        table.pushScope();
        inDecoratorFieldDefault = true;
        for (size_t i = 0; i < deco->fields.size(); i++) {
            if (i > 0 && i - 1 < structType->fields.size()) {
                VariableSymbol symbol;
                symbol.name = deco->fields[i - 1].name;
                symbol.type = structType->fields[i - 1].type;
                symbol.mutable_ = false;
                table.defineVariable(std::move(symbol));
            }
            const Expr& initializer = deco->fields[i].default_;
            if (!initializer) continue;
            seedExpectedValue(initializer, i < structType->fields.size() ? structType->fields[i].type : IrType{});
            resolveExpr(initializer);
        }
        inDecoratorFieldDefault = false;
        table.popScope();
        table.stability.leave(std::move(stabilityOwner));
    }
    // Resolve impl method bodies (self + declared params in scope)
    for (const TopLevel& item : source.items) {
        const TopLevelImpl* impl = as<TopLevelImpl>(item);
        if (!impl) continue;
        // `@UncheckedCast` opts the whole impl out of body type-checking.
        bool unchecked = std::any_of(impl->annotations.begin(), impl->annotations.end(),
                                     [](const Annotation& a) { return a.name == "UncheckedCast"; });
        if (unchecked) continue;
        std::vector<std::string> names;
        for (const FuncDecl& method : impl->methods) names.push_back(method.name);
        bool overloadedCtors = ctorCount(names) > 1;
        for (const FuncDecl& method : impl->methods) {
            // Checked as the function it was lifted to, which is what its calls are.
            if (expandsWithItsTypes(method) && table.lookupFunction(impl->typeName + "__" + method.name)) continue;
            asDeclared(memberSymbol(impl->typeName, method, false), [&] { resolveMethod(*impl, method, overloadedCtors); });
        }
    }
    return errors;
}

void TypeResolver::resolveMethod(const TopLevelImpl& item, const FuncDecl& method, bool overloadedCtors) {
    const FunctionSymbol* func = table.lookupFunction(memberSymbol(item.typeName, method, overloadedCtors));
    if (!func) return;
    std::optional<SemanticOwner> previousFactOwner = table.semanticFacts.enterOwner(func->name, method.line);
    StabilityRecorder::Owner stabilityOwner = table.stability.enterMethod(item, method);
    table.pushScope();
    checkParameterDefaults(method.params, func->params);
    if (method.precompiled) {
        table.popScope();
        table.semanticFacts.leaveOwner(std::move(previousFactOwner));
        table.stability.leave(std::move(stabilityOwner));
        return;
    }
    for (size_t index = 0; index < func->params.size(); index++) {
        const auto& [name, type] = func->params[index];
        bool isMutable = name != "self" || method.receiverModifier != ParamModifier::SHARED;
        bool isReceiver = index == 0 && method.declaresReceiver;
        const Param* written = index >= 1 && index - 1 < method.params.size() ? &method.params[index - 1] : nullptr;
        bool shared = isReceiver ? method.receiverModifier == ParamModifier::SHARED : (written && isSharedBorrow(*written));
        TypeRef declaredRef;
        if (isReceiver) {
            std::vector<std::string> names = item.typeParams;
            if (names.empty()) {
                if (const StructType* s = table.lookupStruct(item.typeName)) names = s->typeParams;
            }
            TypeRefNamed receiverRef;
            receiverRef.name = item.typeName;
            for (const std::string& n : names) {
                TypeRefNamed arg;
                arg.name = n;
                receiverRef.args.push_back(make(arena, std::move(arg)));
            }
            if (!method.receiverArgs.empty()) receiverRef.args = method.receiverArgs;
            declaredRef = make(arena, std::move(receiverRef));
        } else if (written) {
            declaredRef = written->type;
        }
        VariableSymbol symbol;
        symbol.name = name;
        symbol.type = type;
        symbol.mutable_ = isMutable;
        symbol.sharedBorrow = shared;
        symbol.receiver = isReceiver;
        symbol.declaredRef = declaredRef;
        table.defineVariable(std::move(symbol));
        if (const VariableSymbol* defined = table.lookupVariable(name)) table.semanticFacts.declaration(*defined, method.line);
        bool given = isReceiver ? method.receiverModifier == ParamModifier::NONE : written && givenByValue(*written);
        if (given) rememberGiven(func->name, name);
        const IrTypeFunction* callable = irAs<IrTypeFunction>(type);
        if (callable && !callable->isEscaping) {
            if (const VariableSymbol* defined = table.lookupVariable(name)) {
                closureBorrows.emplace(defined, std::vector<ClosureBorrow>{{name, std::nullopt, method.line}});
            }
        }
    }
    bool unnamedReceiverTuple = method.contextualParams > 0 && method.receiverName == "__receiver0";
    IrType receiverTupleType;
    if (unnamedReceiverTuple) {
        IrTypeTuple tuple;
        for (size_t i = 0; i < func->params.size() && i < (size_t)(1 + method.contextualParams); i++) tuple.elements.push_back(func->params[i].second);
        receiverTupleType = make(arena, std::move(tuple));
        VariableSymbol self;
        self.name = "self";
        self.type = receiverTupleType;
        self.mutable_ = false;
        table.defineVariable(std::move(self));
    }
    std::optional<std::string> savedReceiver = currentReceiverType;
    bool savedReactive = reactiveContext;
    std::optional<std::string> savedModule = currentModule;
    std::optional<std::string> savedMemberName = currentMemberName;
    std::string savedFunction = std::exchange(checkedFunction, func->name);
    currentReceiverType = item.typeName;
    currentMemberName = method.writtenName();
    currentModule = item.declaringModule;
    reactiveContext = method.isReactive;
    bool savedAsync = asyncContext;
    asyncContext = method.isTask;
    // The receiver is a contextual value under the name it was declared with.
    ContextFrame frame;
    {
        IrTypeNamed owner;
        owner.name = item.typeName;
        for (const TypeRef& argument : method.receiverArgs) owner.args.push_back(IrTypes::resolve(arena, argument));
        IrType receiverType = receiverTupleType ? receiverTupleType : IrType(make(arena, std::move(owner)));
        frame.values.emplace_back(make(arena, ExprIdentifier{receiverTupleType ? "self" : method.receiverName, method.line, method.column}),
                                  receiverType);
        size_t contextual = (size_t)std::max(0, method.contextualParams);
        for (size_t i = 1; i < func->params.size() && i <= contextual; i++) {
            frame.values.emplace_back(make(arena, ExprIdentifier{func->params[i].first, method.line, method.column}), func->params[i].second);
        }
        frame.prefersMembers = false;
    }
    contextualValues.push_back(std::move(frame));
    std::optional<std::string> savedUndeclaredReturn = undeclaredReturnOf;
    std::optional<std::vector<std::string>> savedOrigins = declaredOrigins;
    undeclaredReturnOf = undeclaredReturnName(method);
    checkBorrowOrigins(method, method.receiverName);
    declaredOrigins = returnedBorrowOrigins(method.returnType.ref);
    SuspensionState savedSuspendable = enterSuspendable(method);
    OrderedSet<std::string> savedBorrowed = borrowedNames;
    borrowedNames = borrowedNamesOf(method, method.receiverModifier != ParamModifier::NONE ? std::optional<std::string>(method.receiverName) : std::nullopt);
    rememberLentParameters(borrowedNames, method.params);
    OrderedSet<std::string> savedShared = sharedBorrowedNames;
    sharedBorrowedNames = sharedBorrowedNamesOf(method, method.receiverName);
    OrderedSet<std::string> savedLent = std::exchange(lentNames, lentNamesOf(method));
    OrderedMap<std::string, int32_t> savedMethodMoves = movedBindings;
    movedBindings.clear();
    OrderedMap<const VariableSymbol*, ActiveBorrow> savedBorrows = std::exchange(activeBorrows, {});
    HeldState savedHeld = std::exchange(held, {});
    OrderedSet<std::string> savedMethodTypeParams = currentFuncTypeParams;
    std::vector<std::string> ownerParams;
    if (const StructType* s = table.lookupStruct(item.typeName)) ownerParams = s->typeParams;
    currentFuncTypeParams = {};
    for (const std::string& p : method.typeParams) currentFuncTypeParams.add(p);
    for (const std::string& p : ownerParams) currentFuncTypeParams.add(p);
    // No descriptor tells the one body of a generic member what its own type parameters are.
    if (!method.typeParams.empty()) noteComputed();
    noteReturnedClosure(method.returnType.ref);
    OrderedMap<std::string, Bounds::BoundSet> savedMethodBounds = currentTypeParamBounds;
    // The type's parameters carry the type's bounds and those the member's own clause adds for them.
    const TopLevelPack* generic = genericDeclaration(item.typeName);
    OrderedMap<std::string, Bounds::BoundSet> typeBounds = declaredBounds(ownerParams, generic ? generic->whereClause : Expr{});
    std::vector<std::string> ownerOnly;
    for (const std::string& p : ownerParams) {
        if (!contains(method.typeParams, p)) ownerOnly.push_back(p);
    }
    OrderedMap<std::string, Bounds::BoundSet> memberOwnerBounds = declaredBounds(ownerOnly, method.whereClause);
    currentTypeParamBounds = {};
    for (const std::string& param : ownerParams) {
        Bounds::BoundSet bounds;
        if (const Bounds::BoundSet* t = typeBounds.get(param)) {
            for (const Bounds::Bound& b : t->items) bounds.add(b);
        }
        if (const Bounds::BoundSet* m = memberOwnerBounds.get(param)) {
            for (const Bounds::Bound& b : m->items) bounds.add(b);
        }
        currentTypeParamBounds.set(param, std::move(bounds));
    }
    for (const auto& [param, bounds] : declaredBounds(method.typeParams, method.whereClause)) currentTypeParamBounds.set(param, bounds);
    bool savedGenericReturn = nonNullGenericReturn;
    nonNullGenericReturn = method.returnType.isExplicit() && isNonNullGenericPosition(method.returnType.ref);
    bool savedReturnsBorrow = returnsBorrow;
    returnsBorrow = borrowedResult(method.returnType.ref);
    TypeRef savedReturnRef = std::exchange(returnRef, method.returnType.ref);
    pathEnds = false;
    std::optional<std::vector<std::string>> savedFailSets = std::exchange(declaredFailSets, std::nullopt);
    if (const TypeRefFailable* failable = as<TypeRefFailable>(method.returnType.ref)) declaredFailSets = failable->errSets;
    checkFailsAsPromised(item, method);
    withFailures(Failures::CALLER, [&] { resolveBody(method.body, func->returnType); });
    declaredFailSets = savedFailSets;
    returnsBorrow = savedReturnsBorrow;
    returnRef = savedReturnRef;
    nonNullGenericReturn = savedGenericReturn;
    currentFuncTypeParams = savedMethodTypeParams;
    currentTypeParamBounds = savedMethodBounds;
    checkBorrowedArraysWhole(borrowedNames);
    if (method.declaresReceiver) {
        checkChangeIsRead(func->name, method.receiverName, "declare the member '!." + method.writtenName() + "' to change what it is called on");
    }
    checkChangesAreRead(func->name, method.params);
    emptiedArrays = {};
    movedBindings = savedMethodMoves;
    activeBorrows = std::move(savedBorrows);
    held = std::move(savedHeld);
    borrowedNames = savedBorrowed;
    sharedBorrowedNames = savedShared;
    lentNames = savedLent;
    leaveSuspendable(savedSuspendable);
    declaredOrigins = savedOrigins;
    undeclaredReturnOf = savedUndeclaredReturn;
    contextualValues.pop_back();
    currentReceiverType = savedReceiver;
    checkedFunction = std::move(savedFunction);
    currentMemberName = savedMemberName;
    currentModule = savedModule;
    reactiveContext = savedReactive;
    asyncContext = savedAsync;
    table.popScope();
    table.semanticFacts.leaveOwner(std::move(previousFactOwner));
    table.stability.leave(std::move(stabilityOwner));
}

std::string TypeResolver::selfToReceiver(const std::string& name) {
    return name == "Self" ? currentReceiverType.value_or(name) : name;
}

IrType TypeResolver::inferredTargetType(const Expr& expr) {
    const ExprIdentifier* id = as<ExprIdentifier>(expr);
    if (!id) return IrType{};
    const VariableSymbol* variable = table.lookupVariable(id->name);
    return variable ? variable->type : IrType{};
}

std::optional<std::string> TypeResolver::unionNameOf(const IrType& type) {
    const IrTypeNamed* named = irAs<IrTypeNamed>(type);
    if (!named) return std::nullopt;
    const StructType* s = table.lookupStruct(named->name);
    if (s && s->isUnion) return named->name;
    return std::nullopt;
}

bool TypeResolver::isTypeProperty(const TypeRefNamed& type) {
    return TypeFunctionEvaluator::declarationNameFor(type, typePropertyNames).has_value();
}

bool TypeResolver::validateSignatureType(const TypeRef& ref, int32_t line, const OrderedSet<std::string>& typeParams) {
    bool valid = true;
    std::function<void(const TypeRef&)> visit = [&](const TypeRef& type) {
        switch (type.kind()) {
            case TypeRefKind::Named: {
                const TypeRefNamed& n = cast<TypeRefNamed>(type);
                bool known = TypeFunctionCall::isCall(n) || n.name == "*" || typeParams.contains(n.name) ||
                             // `promote<T, U>` reads as a generic type but names a `deepinline prop`.
                             isTypeProperty(n) || IrTypes::isPrimitiveName(n.name) ||
                             // `IrType.Array` is the compiler's own.
                             n.name == Intrinsics::ARRAY || table.lookupStruct(n.name) || table.lookupEnum(n.name) ||
                             table.lookupFail(n.name) || table.lookupSpec(n.name) || table.lookupAlias(n.name) || table.lookupSlot(n.name);
                if (!known) {
                    errors.push_back("line " + str(line) + ": undefined type '" + displayName(type) + "'");
                    valid = false;
                }
                for (const TypeRef& a : n.args) visit(a);
                break;
            }
            case TypeRefKind::Array: visit(cast<TypeRefArray>(type).element); break;
            case TypeRefKind::Map:
                visit(cast<TypeRefMap>(type).key);
                visit(cast<TypeRefMap>(type).value);
                break;
            case TypeRefKind::Set: visit(cast<TypeRefSet>(type).element); break;
            case TypeRefKind::Function: {
                const TypeRefFunction& f = cast<TypeRefFunction>(type);
                for (const TypeRef& p : f.params) visit(p);
                for (const TypeRef& r : f.receivers) visit(r);
                visit(f.ret);
                break;
            }
            case TypeRefKind::Tuple:
                for (const TypeRef& e : cast<TypeRefTuple>(type).elements) visit(e);
                break;
            case TypeRefKind::Nullable: visit(cast<TypeRefNullable>(type).inner); break;
            case TypeRefKind::Failable: visit(cast<TypeRefFailable>(type).ok); break;
            case TypeRefKind::Pointer: visit(cast<TypeRefPointer>(type).inner); break;
            case TypeRefKind::Reference: visit(cast<TypeRefReference>(type).inner); break;
            default: break;
        }
    };
    visit(ref);
    return valid;
}

void TypeResolver::resolveFunction(const FuncDecl& func) {
    const FunctionSymbol* symbol = table.lookupFunction(func.name);
    if (!symbol) return;
    OrderedSet<std::string> typeParams;
    for (const std::string& p : func.typeParams) typeParams.add(p);
    bool signatureValid = true;
    for (const Param& param : func.params) {
        if (!validateSignatureType(param.type, func.line, typeParams)) signatureValid = false;
    }
    if (func.returnType.isExplicit() && !validateSignatureType(func.returnType.ref, func.line, typeParams)) signatureValid = false;
    if (!signatureValid) return;
    if (func.name == "main") {
        if (std::optional<std::string> error = mainParametersError(func, symbol->params)) errors.push_back("line " + str(func.line) + ": " + *error);
    }
    std::optional<SemanticOwner> previousFactOwner = table.semanticFacts.enterOwner(symbol->name, func.line);

    table.pushScope();
    // A const type parameter is an integer the body may read.
    for (const std::string& constParam : func.constParams) {
        VariableSymbol symbolOf;
        symbolOf.name = constParam;
        symbolOf.type = IrTypes::intType();
        symbolOf.mutable_ = false;
        table.defineVariable(std::move(symbolOf));
    }
    checkParameterDefaults(func.params, symbol->params, func.isInline ? func.typeParams : std::vector<std::string>{});
    // Its body was checked when its package was compiled.
    if (func.precompiled) {
        table.popScope();
        table.semanticFacts.leaveOwner(std::move(previousFactOwner));
        return;
    }
    // Register parameters as local variables
    for (size_t i = 0; i < symbol->params.size(); i++) {
        const auto& [name, type] = symbol->params[i];
        const Param* param = i < func.params.size() ? &func.params[i] : nullptr;
        // Only an exclusive borrow (`x!`) lets the callee write through it.
        ParamModifier modifier = param ? param->modifier : ParamModifier::NONE;
        const TypeRefNamed* ref = param ? as<TypeRefNamed>(param->type) : nullptr;
        VariableSymbol variable;
        variable.name = name;
        variable.type = type;
        variable.mutable_ = writable(modifier);
        variable.sharedBorrow = param && isSharedBorrow(*param);
        variable.nonNullGeneric = ref && contains(func.typeParams, ref->name);
        variable.declaredRef = param ? param->type : TypeRef{};
        table.defineVariable(std::move(variable));
        if (const VariableSymbol* defined = table.lookupVariable(name)) table.semanticFacts.declaration(*defined, func.line);
        if (param && givenByValue(*param)) rememberGiven(symbol->name, name);
        const IrTypeFunction* callable = irAs<IrTypeFunction>(type);
        if (callable && !callable->isEscaping) {
            if (const VariableSymbol* defined = table.lookupVariable(name)) {
                closureBorrows.emplace(defined, std::vector<ClosureBorrow>{{name, std::nullopt, func.line}});
            }
        }
    }
    // `T ?! ErrSet` enforcement: the function's declared error sets.
    std::optional<std::vector<std::string>> savedFailSets = declaredFailSets;
    declaredFailSets = std::nullopt;
    if (const TypeRefFailable* failable = as<TypeRefFailable>(func.returnType.ref)) declaredFailSets = failable->errSets;
    bool savedUnsafe = unsafeContext;
    std::optional<std::string> savedReceiver = currentReceiverType;
    OrderedSet<std::string> savedFuncTypeParams = currentFuncTypeParams;
    bool savedReactive = reactiveContext;
    unsafeContext = func.isUnsafe;
    currentReceiverType = std::nullopt;
    currentFuncTypeParams = typeParams;
    std::string savedFunction = std::exchange(checkedFunction, func.name);
    noteReturnedClosure(func.returnType.ref);
    bool savedInline = inInlineFunction;
    inInlineFunction = func.isInline;
    OrderedMap<std::string, Bounds::BoundSet> savedTypeParamBounds = currentTypeParamBounds;
    currentTypeParamBounds = declaredBounds(func.typeParams, func.whereClause);
    reactiveContext = func.isReactive;
    asyncContext = func.isTask;
    std::optional<std::string> savedUndeclaredReturn = undeclaredReturnOf;
    std::optional<std::vector<std::string>> savedOrigins = declaredOrigins;
    OrderedMap<std::string, int32_t> savedMoves = movedBindings;
    movedBindings.clear();
    OrderedMap<const VariableSymbol*, ActiveBorrow> savedBorrows = std::exchange(activeBorrows, {});
    HeldState savedHeld = std::exchange(held, {});
    undeclaredReturnOf = undeclaredReturnName(func);
    checkBorrowOrigins(func, std::nullopt);
    declaredOrigins = returnedBorrowOrigins(func.returnType.ref);
    SuspensionState savedSuspendable = enterSuspendable(func);
    OrderedSet<std::string> savedBorrowed = borrowedNames;
    borrowedNames = borrowedNamesOf(func, std::nullopt);
    rememberLentParameters(borrowedNames, func.params);
    OrderedSet<std::string> savedShared = sharedBorrowedNames;
    sharedBorrowedNames = sharedBorrowedNamesOf(func, std::nullopt);
    OrderedSet<std::string> savedLent = std::exchange(lentNames, lentNamesOf(func));
    bool savedGenericReturn = nonNullGenericReturn;
    nonNullGenericReturn = func.returnType.isExplicit() && isNonNullGenericPosition(func.returnType.ref);
    bool savedReturnsBorrow = returnsBorrow;
    returnsBorrow = borrowedResult(func.returnType.ref);
    TypeRef savedReturnRef = std::exchange(returnRef, func.returnType.ref);
    pathEnds = false;
    // Nothing calls `main`: what it passes on ends the program.
    withFailures(func.name == "main" ? Failures::HANDLED : Failures::CALLER, [&] { resolveBody(func.body, symbol->returnType); });
    returnsBorrow = savedReturnsBorrow;
    returnRef = savedReturnRef;
    nonNullGenericReturn = savedGenericReturn;
    checkBorrowedArraysWhole(borrowedNames);
    checkChangesAreRead(symbol->name, func.params);
    emptiedArrays = {};
    borrowedNames = savedBorrowed;
    sharedBorrowedNames = savedShared;
    lentNames = savedLent;
    leaveSuspendable(savedSuspendable);
    declaredOrigins = savedOrigins;
    undeclaredReturnOf = savedUndeclaredReturn;
    movedBindings = savedMoves;
    activeBorrows = std::move(savedBorrows);
    held = std::move(savedHeld);
    currentReceiverType = savedReceiver;
    currentFuncTypeParams = savedFuncTypeParams;
    checkedFunction = std::move(savedFunction);
    inInlineFunction = savedInline;
    currentTypeParamBounds = savedTypeParamBounds;
    unsafeContext = savedUnsafe;
    reactiveContext = savedReactive;
    declaredFailSets = savedFailSets;
    table.popScope();
    table.semanticFacts.leaveOwner(std::move(previousFactOwner));
}

/** [settled]: the type parameters each call settles, where `value: T = .()` is whatever type that is. */
void TypeResolver::checkParameterDefaults(const std::vector<Param>& params, const std::vector<std::pair<std::string, IrType>>& resolved,
                                          const std::vector<std::string>& settled) {
    // By name: a receiver, a contextual parameter or `self` may stand before the written ones.
    OrderedMap<std::string, IrType> types;
    for (const auto& [name, type] : resolved) types.set(name, type);
    for (const Param& param : params) {
        const Expr& defaultValue = param.defaultValue;
        if (!defaultValue) continue;
        const IrType* declared = types.get(param.name);
        if (!declared || param.told) continue;
        const TypeRefNamed* written = as<TypeRefNamed>(param.type);
        if (is<ExprInferredMember>(defaultValue) && written && contains(settled, written->name)) continue;
        bool savedDeclares = std::exchange(table.declaresDefaults, true);
        seedExpectedValue(defaultValue, *declared);
        seedLiteralWidth(defaultValue, *declared);
        IrType actual = resolveExpr(defaultValue);
        table.declaresDefaults = savedDeclares;
        if (!actual) continue;
        if (!isCompatible(*declared, adoptLiteralType(defaultValue, actual, *declared))) {
            errors.push_back("line " + str(lineOf(defaultValue)) + ": the default of '" + param.name + "' is " + shown(actual) +
                             ", but the parameter is " + shown(*declared));
        } else if (param.modifier == ParamModifier::NONE && !lentOrNone(param.type)) {
            // Each call that leaves the argument out is given it, to own.
            checkByValueTransfer(defaultValue, *declared, lineOf(defaultValue), true);
        }
    }
}

std::optional<std::vector<std::string>> TypeResolver::returnedBorrowOrigins(const TypeRef& ref) {
    switch (ref.kind()) {
        case TypeRefKind::Reference: {
            const TypeRefReference& r = cast<TypeRefReference>(ref);
            if (r.origins.empty()) return std::nullopt;
            return r.origins;
        }
        case TypeRefKind::Failable: return returnedBorrowOrigins(cast<TypeRefFailable>(ref).ok);
        case TypeRefKind::Nullable: return returnedBorrowOrigins(cast<TypeRefNullable>(ref).inner);
        default: return std::nullopt;
    }
}

bool TypeResolver::borrowedResult(const TypeRef& ref) {
    switch (ref.kind()) {
        case TypeRefKind::Reference: return true;
        case TypeRefKind::Failable: return borrowedResult(cast<TypeRefFailable>(ref).ok);
        case TypeRefKind::Nullable: return borrowedResult(cast<TypeRefNullable>(ref).inner);
        default: return false;
    }
}

std::vector<std::string> TypeResolver::allBorrowOrigins(const TypeRef& ref) {
    std::vector<std::string> out;
    switch (ref.kind()) {
        case TypeRefKind::Reference:
            out = cast<TypeRefReference>(ref).origins;
            appendAll(out, allBorrowOrigins(cast<TypeRefReference>(ref).inner));
            return out;
        case TypeRefKind::Failable: return allBorrowOrigins(cast<TypeRefFailable>(ref).ok);
        case TypeRefKind::Nullable: return allBorrowOrigins(cast<TypeRefNullable>(ref).inner);
        case TypeRefKind::Array: return allBorrowOrigins(cast<TypeRefArray>(ref).element);
        case TypeRefKind::Set: return allBorrowOrigins(cast<TypeRefSet>(ref).element);
        case TypeRefKind::Map:
            out = allBorrowOrigins(cast<TypeRefMap>(ref).key);
            appendAll(out, allBorrowOrigins(cast<TypeRefMap>(ref).value));
            return out;
        case TypeRefKind::Tuple:
            for (const TypeRef& e : cast<TypeRefTuple>(ref).elements) appendAll(out, allBorrowOrigins(e));
            return out;
        case TypeRefKind::Named:
            for (const TypeRef& a : cast<TypeRefNamed>(ref).args) appendAll(out, allBorrowOrigins(a));
            return out;
        case TypeRefKind::Pointer: return allBorrowOrigins(cast<TypeRefPointer>(ref).inner);
        case TypeRefKind::Function:
            for (const TypeRef& p : cast<TypeRefFunction>(ref).params) appendAll(out, allBorrowOrigins(p));
            appendAll(out, allBorrowOrigins(cast<TypeRefFunction>(ref).ret));
            return out;
        default: return out;
    }
}

void TypeResolver::checkBorrowOrigins(const FuncDecl& decl, const std::optional<std::string>& receiver) {
    std::vector<std::string> declared = allBorrowOrigins(decl.returnType.ref);
    if (declared.empty()) return;
    OrderedSet<std::string> borrowed;
    for (const Param& p : decl.params) {
        if (is<TypeRefReference>(p.type) || p.modifier != ParamModifier::NONE) borrowed.add(p.name);
    }
    if (receiver) borrowed.add(*receiver);
    for (const std::string& origin : distinct(declared)) {
        if (borrowed.contains(origin)) continue;
        bool byValue = std::any_of(decl.params.begin(), decl.params.end(), [&](const Param& p) { return p.name == origin; });
        if (byValue) {
            errors.push_back("line " + str(decl.line) + ": '" + decl.name + "' cannot borrow from '" + origin +
                             "' - it is passed by value, so it does not outlive the call; declare it as a borrow to return one");
        } else {
            std::vector<std::string> names(borrowed.begin(), borrowed.end());
            errors.push_back("line " + str(decl.line) + ": '" + decl.name + "' names borrow origin '" + origin +
                             "', which is not one of its borrowed parameters" + (names.empty() ? std::string() : " (" + join(names, ", ") + ")"));
        }
    }
}

std::optional<std::string> TypeResolver::borrowRoot(const Expr& expr) {
    switch (expr.kind()) {
        case ExprKind::Grouping: return borrowRoot(cast<ExprGrouping>(expr).expr);
        case ExprKind::Identifier: return cast<ExprIdentifier>(expr).name;
        case ExprKind::Isolated: {
            const ExprIsolated& i = cast<ExprIsolated>(expr);
            return isBorrow(i.op) ? borrowRoot(i.value) : std::nullopt;
        }
        case ExprKind::Member: return borrowRoot(cast<ExprMember>(expr).target);
        case ExprKind::Index: return borrowRoot(cast<ExprIndex>(expr).target);
        default: return std::nullopt;
    }
}

void TypeResolver::checkReturnedOrigin(const Expr& value, int32_t line) {
    if (!declaredOrigins) return;
    const std::vector<std::string>& declared = *declaredOrigins;
    for (const Expr& branch : returnedBranches(value)) {
        std::optional<std::string> root = borrowRoot(branch);
        if (!root || contains(declared, *root)) continue;
        if (!table.lookupVariable(*root)) continue;
        std::vector<std::string> quoted;
        for (const std::string& d : declared) quoted.push_back("'" + d + "'");
        errors.push_back("line " + str(line) + ": returns a borrow of '" + *root + "', but the signature says the result is borrowed from " +
                         join(quoted, " or "));
    }
}

void TypeResolver::noteSuspension() {
    if (!suspendableBorrows.empty()) pastSuspension = true;
}

void TypeResolver::checkBorrowAcrossSuspension(const std::string& name, int32_t line) {
    if (!pastSuspension || !suspendableBorrows.contains(name)) return;
    if (!reportedSuspended.add(name)) return;
    errors.push_back("line " + str(line) + ": '" + name +
                     "' is borrowed across a suspension point - the caller's value may not outlive it; transfer ownership with 'take " +
                     name + "', create an independent value with '" + name + ".clone()', or end the borrow before the suspension");
}

TypeResolver::SuspensionState TypeResolver::enterSuspendable(const FuncDecl& decl) {
    SuspensionState saved{suspendableBorrows, pastSuspension, reportedSuspended};
    suspendableBorrows = suspendableBorrowsOf(decl);
    pastSuspension = false;
    reportedSuspended.clear();
    return saved;
}

void TypeResolver::leaveSuspendable(const SuspensionState& saved) {
    suspendableBorrows = saved.borrows;
    pastSuspension = saved.past;
    reportedSuspended = saved.reported;
}

OrderedSet<std::string> TypeResolver::sharedBorrowedNamesOf(const FuncDecl& decl, const std::optional<std::string>& receiver) {
    OrderedSet<std::string> names;
    for (const Param& p : decl.params) {
        if (isSharedBorrow(p)) names.add(p.name);
    }
    if (decl.receiverModifier == ParamModifier::SHARED && receiver) names.add(*receiver);
    return names;
}

void TypeResolver::checkChangesAreRead(const std::string& owner, const std::vector<Param>& params) {
    for (const Param& param : params) {
        checkChangeIsRead(owner, param.name, "declare it '" + param.name + ": " + displayName(param.type) + "!' to change the caller's");
    }
}

bool TypeResolver::givenByValue(const Param& param) {
    return param.modifier == ParamModifier::NONE && !param.returnsOwnership && !lentOrNone(param.type);
}

bool TypeResolver::isSharedBorrow(const Param& param) {
    switch (param.modifier) {
        case ParamModifier::SHARED: return true;
        case ParamModifier::EXCLUSIVE: return false;
        case ParamModifier::NONE: {
            const TypeRefReference* r = as<TypeRefReference>(param.type);
            return r && r->kind == RefKind::BORROWED;
        }
    }
    return false;
}

OrderedSet<std::string> TypeResolver::borrowedNamesOf(const FuncDecl& decl, const std::optional<std::string>& receiver) {
    OrderedSet<std::string> names;
    for (const Param& p : decl.params) {
        if (is<TypeRefReference>(p.type) || p.modifier != ParamModifier::NONE) names.add(p.name);
    }
    if (receiver) names.add(*receiver);
    return names;
}

OrderedSet<std::string> TypeResolver::lentNamesOf(const FuncDecl& decl) {
    OrderedSet<std::string> names;
    for (const Param& p : decl.params) {
        if (p.returnsOwnership) names.add(p.name);
    }
    return names;
}

OrderedSet<std::string> TypeResolver::suspendableBorrowsOf(const FuncDecl& decl) {
    OrderedSet<std::string> names;
    if (!decl.isTask) return names;
    for (const Param& p : decl.params) {
        if (is<TypeRefReference>(p.type) || p.modifier != ParamModifier::NONE) names.add(p.name);
    }
    return names;
}

std::vector<Expr> TypeResolver::returnedBranches(const Expr& value) {
    if (const ExprIfExpr* i = as<ExprIfExpr>(value)) {
        std::vector<Expr> out = returnedBranches(i->thenExpr);
        appendAll(out, returnedBranches(i->elseExpr));
        return out;
    }
    return {value};
}

/** returnedBranches, each with its type: [type], the `if`'s, unless an `if` sees its branches as a spec, where each has its own. */
std::vector<std::pair<Expr, IrType>> TypeResolver::typedBranches(const Expr& value, const IrType& type) {
    const ExprIfExpr* i = as<ExprIfExpr>(value);
    if (!i) return {{value, type}};
    auto own = specBranchTypes.find(i);
    bool seen = own != specBranchTypes.end();
    std::vector<std::pair<Expr, IrType>> out = typedBranches(i->thenExpr, seen ? own->second.first : type);
    appendAll(out, typedBranches(i->elseExpr, seen ? own->second.second : type));
    return out;
}

OrderedMap<std::string, const VariableSymbol*> TypeResolver::narrowedBy(const Expr& condition, bool outcome) {
    OrderedMap<std::string, const VariableSymbol*> out;
    for (const std::string& name : OptionalNarrowing::proven(condition, outcome)) {
        const VariableSymbol* symbol = table.lookupVariable(name);
        if (OptionalNarrowing::narrowable(symbol)) out.set(name, symbol);
    }
    return out;
}

OrderedMap<std::string, Bounds::BoundSet> TypeResolver::declaredBounds(const std::vector<std::string>& typeParams, const Expr& clause) {
    OrderedMap<std::string, Bounds::BoundSet> out;
    for (const auto& [param, specs] : Bounds::declared(typeParams, clause)) out.set(param, Bounds::implied(arena, specs, table, param));
    return out;
}

ConstraintEvaluator::Assumed TypeResolver::assumedTypeParams() {
    ConstraintEvaluator::Assumed out;
    for (const std::string& param : currentFuncTypeParams) {
        const Bounds::BoundSet* bounds = currentTypeParamBounds.get(param);
        out.set(param, bounds ? bounds->items : std::vector<Bounds::Bound>{});
    }
    return out;
}

bool TypeResolver::isNonNullGenericPosition(const TypeRef& ref) {
    const TypeRefNamed* n = as<TypeRefNamed>(ref);
    return n && n->args.empty() && currentFuncTypeParams.contains(n->name);
}

IrType TypeResolver::typeMetaMember(const std::string& name) {
    if (!program) return IrType{};
    const FuncDecl* member = nullptr;
    for (const TopLevel& item : program->items) {
        const TopLevelImpl* impl = as<TopLevelImpl>(item);
        if (!impl || !(impl->typeName == "Type" || endsWith(impl->typeName, "__Type"))) continue;
        for (const FuncDecl& m : impl->methods) {
            if (m.name == name) {
                member = &m;
                break;
            }
        }
        if (member) break;
    }
    // A scope's members are lifted out of their impl, so the meta-type's are reached as any scope member is.
    if (!member) {
        for (const TopLevel& item : program->items) {
            const TopLevelFunc* f = as<TopLevelFunc>(item);
            if (f && f->decl.memberCallStyle == MemberCallStyle::PROPERTY && (f->decl.name == name || endsWith(f->decl.name, "__" + name))) {
                member = &f->decl;
                break;
            }
        }
    }
    if (!member || !member->returnType.isExplicit()) return IrType{};
    return tryResolveType(member->returnType.ref, 0);
}

IrType TypeResolver::typeMetaMemberFallback(const std::string& name) {
    if (const FuncDecl* prop = AzStdlib::bridgeProperty("std.core.Type", name)) return tryResolveType(prop->returnType.ref, 0);
    return IrType{};
}

/** The `reflect<T>` query [expr] makes of a type parameter where an `inline func` may make it, or null. */
const ExprCall* TypeResolver::parameterQuery(const Expr& expr, const char* query) {
    const ExprCall* call = inInlineFunction ? as<ExprCall>(expr) : nullptr;
    if (!call || call->callee != query || call->args.size() != 1 || call->typeArgs.size() != 1) return nullptr;
    const ExprIdentifier* asked = as<ExprIdentifier>(call->args[0]);
    return asked && currentFuncTypeParams.contains(asked->name) ? call : nullptr;
}

/** What `reflect<T>.annotMeta<D>.field` is: the type decorator `D` declares [field] with. */
IrType TypeResolver::decoratorFieldType(const ExprCall& query, const std::string& field) {
    const TypeRefNamed* asked = as<TypeRefNamed>(query.typeArgs[0]);
    if (!asked || !program) return IrType{};
    for (const TopLevel& item : program->items) {
        const TopLevelDeco* decorator = as<TopLevelDeco>(item);
        if (!decorator || decorator->name != asked->name) continue;
        for (const PackField& declared : decorator->fields) {
            if (declared.name == field) return tryResolveType(declared.type, query.line);
        }
    }
    return IrType{};
}

std::optional<CaptureMode> TypeResolver::checkCapture(const std::string& name, int32_t line) {
    if (lambdaFrames.empty()) return std::nullopt;
    std::optional<int32_t> index = table.variableScopeIndex(name);
    if (!index || *index == 0) return std::nullopt;
    const VariableSymbol* outer = table.lookupVariable(name);
    if (!outer) return std::nullopt;
    // Outermost first, and every frame the binding has to cross.
    std::optional<CaptureMode> mode;
    for (LambdaFrame& frame : lambdaFrames) {
        if (*index >= frame.floor) continue;
        if (const CaptureMode* already = frame.inferred.get(name)) {
            mode = *already;
            continue;
        }
        if (const CaptureExclusion* exclusion = frame.excluded.get(name)) {
            errors.push_back("line " + str(line) + ": '" + name + "' is excluded from this lambda's captures by 'without " + name +
                             "' at line " + str(exclusion->line) + "; remove that fence, pass the value, or supply it as a receiver");
            return std::nullopt;
        }
        if (!frame.defaultMode) {
            errors.push_back("line " + str(line) + ": '" + name +
                             "' is not in scope - a lambda with no capture list cannot reach the scope around it; write '[" + name +
                             ".&]' to reference it, '[" + name + ".!]' to write it, '[" + name +
                             "]' to copy it, or '[&]' to capture what the body reads");
            return std::nullopt;
        }
        Capture capture{name, name, *frame.defaultMode, line};
        checkCaptureMode(capture, outer->type);
        frame.inferred.set(name, *frame.defaultMode);
        mode = *frame.defaultMode;
    }
    if (!mode) return std::nullopt;
    defineCapture(Capture{name, name, *mode, line}, *outer);
    return mode;
}

void TypeResolver::defineCapture(const Capture& capture, const VariableSymbol& outer) {
    Passing shown = passingOf(&outer, false);
    table.defineVariable(capturedSymbol(capture, outer));
    const VariableSymbol* own = table.lookupVariable(capture.name);
    if (capture.mode == CaptureMode::MUTABLE) rememberGivenPart(own, &outer);
    if (!captureOwnsItsValue(capture, outer)) held.capturedFrom[own] = &outer;
    else bindingShows[own] = BindingShows{Passing{false, {own}}, std::move(shown)};
    // `[x.&]`, `[x.!]` and `[take x]` of a borrow reach the same owner's value
    // through the closure's own binding, which owns it no more than `x` does.
    const ActiveBorrow* held = activeBorrows.get(&outer);
    if (held && !captureOwnsItsValue(capture, outer)) activeBorrows.set(table.lookupVariable(capture.name), *held);
}

bool TypeResolver::captureOwnsItsValue(const Capture& capture, const VariableSymbol& outer) {
    if (capture.mode != CaptureMode::COPY && capture.mode != CaptureMode::CLONE) return false;
    // A type parameter's value is duplicated only when its bounds say it can be.
    const TypeRefNamed* named = as<TypeRefNamed>(unborrowed(outer.declaredRef));
    if (named && named->args.empty() && currentFuncTypeParams.contains(named->name)) {
        return typeParamBoundBy(named->name, capture.mode == CaptureMode::COPY ? "Copy" : "Clone");
    }
    // A copied array, set, map, tuple or optional shares what it holds. A type
    // with a name is copied whole, or checkCaptureMode has refused the capture.
    return capture.mode == CaptureMode::CLONE || conformanceName(outer.type).has_value();
}

VariableSymbol TypeResolver::capturedSymbol(const Capture& capture, const VariableSymbol& outer) {
    VariableSymbol symbol;
    symbol.name = capture.name;
    symbol.type = outer.type;
    switch (capture.mode) {
        case CaptureMode::SHARED:
            symbol.mutable_ = false;
            symbol.valueMutable = false;
            break;
        case CaptureMode::MUTABLE:
            symbol.mutable_ = outer.mutable_;
            symbol.valueMutable = outer.valueMutable;
            break;
        default:
            symbol.mutable_ = true;
            symbol.valueMutable = true;
            break;
    }
    return symbol;
}

void TypeResolver::asDeclared(const std::string& name, const std::function<void()>& resolve) {
    bool saved = testContext;
    // A specialization is written for a use, and a test may use anything with a type of its own.
    if (startsWith(name, "__") || (program && program->testScopeMembers.contains(name))) testContext = true;
    size_t start = errors.size();
    resolve();
    for (size_t i = start; i < errors.size(); ++i) errorOwners.emplace(i, name);
    testContext = saved;
}

bool TypeResolver::requireTestCaller(const std::string& name, int32_t line, const std::string& written /*= {}*/) {
    if (testContext) return true;
    if (!program) return true;
    const Visibility* visibility = program->testScopeMembers.get(name);
    if (!visibility) return true;
    errors.push_back("line " + str(line) + ": " + onlyForTests(written.empty() ? name : written, visibility->reach));
    return false;
}

std::vector<Expr> TypeResolver::bindTrailingLambda(const std::vector<Expr>& args, const std::vector<std::pair<std::string, IrType>>& params,
                                                   int32_t offset) {
    int64_t declared = (int64_t)params.size() - offset;
    if ((int64_t)args.size() >= declared || args.empty()) return args;
    if (!is<ExprLambda>(args.back())) return args;
    if (!irIs<IrTypeFunction>(params.back().second)) return args;
    const std::string& lastName = params.back().first;
    for (const Expr& a : args) {
        const ExprNamedArg* named = as<ExprNamedArg>(a);
        if (named && named->name == lastName) return args;
    }
    const Expr& lambda = args.back();
    std::vector<Expr> out(args.begin(), args.end() - 1);
    out.push_back(make(arena, ExprNamedArg{lastName, lambda, lineOf(lambda), cast<ExprLambda>(lambda).column}));
    return out;
}

std::optional<std::vector<Expr>> TypeResolver::positionMethodArguments(const ExprMethodCall& expr, const FunctionSymbol& func, int32_t declared) {
    std::vector<Expr> supplied = bindTrailingLambda(expr.args, func.params, 1);
    bool anyNamed = std::any_of(supplied.begin(), supplied.end(), [](const Expr& a) { return is<ExprNamedArg>(a); });
    if (!anyNamed) {
        if ((int32_t)supplied.size() > declared) return supplied;
        supplied.resize((size_t)declared);
        return supplied;
    }
    std::vector<std::string> names;
    for (size_t i = 1; i < func.params.size(); i++) names.push_back(func.params[i].first);
    std::vector<Expr> slots((size_t)std::max(0, declared));
    for (const Expr& argument : supplied) {
        const ExprNamedArg* named = as<ExprNamedArg>(argument);
        if (!named) continue;
        auto found = std::find(names.begin(), names.end(), named->name);
        int64_t index = found == names.end() ? -1 : found - names.begin();
        if (index < 0) {
            errors.push_back("line " + str(expr.line) + ": method '" + expr.name + "' has no parameter '" + named->name + "'");
            return std::nullopt;
        }
        // One past the last slot fails as an out-of-bounds index.
        if ((size_t)index >= slots.size()) {
            failWith(FailureKind::IndexOutOfBounds, "Index " + str((long long)index) + " out of bounds for length " + str((long long)slots.size()));
        }
        if (slots[(size_t)index]) {
            errors.push_back("line " + str(expr.line) + ": parameter '" + named->name + "' given twice");
            return std::nullopt;
        }
        slots[(size_t)index] = named->value;
    }
    size_t next = 0;
    for (const Expr& argument : supplied) {
        if (is<ExprNamedArg>(argument)) continue;
        while (next < slots.size() && slots[next]) next++;
        if (next >= slots.size()) {
            errors.push_back("line " + str(expr.line) + ": too many arguments for method '" + expr.name + "'");
            return std::nullopt;
        }
        slots[next] = argument;
    }
    return slots;
}

const TopLevelPack* TypeResolver::genericDeclaration(const std::string& name) {
    if (!genericDeclarationsBuilt) {
        genericDeclarationsBuilt = true;
        if (program) {
            for (const TopLevel& item : program->items) {
                if (const TopLevelPack* pack = as<TopLevelPack>(item)) genericDeclarations[pack->name] = pack;
            }
        }
    }
    auto found = genericDeclarations.find(name);
    return found == genericDeclarations.end() ? nullptr : found->second;
}

const TopLevelSlot* TypeResolver::slotDeclaration(const std::string& name) {
    if (!slotDeclarationsBuilt) {
        slotDeclarationsBuilt = true;
        if (program) {
            for (const TopLevel& item : program->items) {
                if (const TopLevelSlot* slot = as<TopLevelSlot>(item)) slotDeclarations[slot->name] = slot;
            }
        }
    }
    auto found = slotDeclarations.find(name);
    return found == slotDeclarations.end() ? nullptr : found->second;
}

/** Case [name] of variant enum [slot], as it is written; null when the program does not show it. */
const SlotVariant* TypeResolver::slotCase(const std::string& slot, const std::string& name) {
    const TopLevelSlot* declaration = slotDeclaration(table.canonicalTypeName(slot));
    for (size_t i = 0; declaration && i < declaration->variants.size(); i++) {
        if (declaration->variants[i].name == name) return &declaration->variants[i];
    }
    return nullptr;
}

}  // namespace azora
