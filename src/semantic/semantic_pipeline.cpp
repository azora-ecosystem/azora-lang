// The semantic pipeline (see semantic_pipeline.h).
#include "semantic/semantic_pipeline.h"

#include "base/numbers.h"
#include "base/text.h"
#include "frontend/ast_util.h"
#include "ir/mangling.h"
#include "semantic/alloc_drop_analyzer.h"
#include "semantic/bound_checker.h"
#include "semantic/ctfe_evaluator.h"
#include "semantic/impl_parameter_aligner.h"
#include "semantic/signature_access_checker.h"
#include "semantic/symbol_collector.h"
#include "semantic/type_resolver.h"

#include <algorithm>
#include <functional>
#include <unordered_map>
#include <unordered_set>

namespace azora {
namespace SemanticPipeline {

namespace {

// A graph is chosen once at the entry point, before any provider is built.
// Keep the original symbol names and source order, including across imports.
// With no selection, existing programs and libraries still compose all graphs.
void selectGraph(Arena& arena, Program& program, std::vector<std::string>& errors) {
    std::unordered_map<std::string, const TopLevelGraph*> graphs;
    for (const TopLevel& item : program.items) {
        if (const auto* graph = as<TopLevelGraph>(item)) {
            if (!graphs.emplace(graph->name, graph).second) {
                errors.push_back("line " + str(graph->line) + ": duplicate graph '" + sourceSymbol(graph->name) + "'");
            }
        }
    }
    if (graphs.empty()) return;
    std::string selected;
    for (TopLevel& item : program.items) {
        const auto* function = as<TopLevelFunc>(item);
        if (!function || function->decl.name != "main") continue;
        TopLevelFunc main = *function;
        std::unordered_set<std::string> locals;
        for (const auto& param : main.decl.params) locals.insert(param.name);
        for (Stmt& stmt : main.decl.body) {
            if (const auto* fin = as<StmtFinDecl>(stmt)) locals.insert(fin->name);
            if (const auto* var = as<StmtVarDecl>(stmt)) locals.insert(var->name);
            if (const auto* let = as<StmtLetDecl>(stmt)) locals.insert(let->name);
            const auto* use = as<StmtUsingContext>(stmt);
            if (!use || use->values.size() != 1) continue;
            const auto* value = as<ExprIdentifier>(use->values.front());
            if (!value || locals.count(value->name) || !graphs.count(value->name)) continue;
            if (!selected.empty() && selected != value->name) {
                errors.push_back("line " + str(use->line) + ": cannot select graph '" + sourceSymbol(value->name) +
                                 "': main already selects graph '" + sourceSymbol(selected) + "'");
                return;
            }
            selected = value->name;
            // Keep the block's lexical scope without evaluating a contextual receiver.
            stmt = make(arena, StmtScope{use->body, use->line, use->column});
        }
        if (!selected.empty()) item = make(arena, std::move(main));
    }
    if (selected.empty()) return;

    std::unordered_set<std::string> included;
    std::vector<std::string> path;
    std::function<void(const TopLevelGraph&)> visit = [&](const TopLevelGraph& graph) {
        if (included.count(graph.name)) return;
        path.push_back(graph.name);
        for (const std::string& child : graph.included) {
            auto found = graphs.find(child);
            std::string at = "line " + str(graph.line) + ": ";
            if (found == graphs.end()) {
                errors.push_back(at + "graph '" + sourceSymbol(graph.name) + "' includes unknown graph '" + sourceSymbol(child) + "'");
                continue;
            }
            auto start = std::find(path.begin(), path.end(), child);
            if (start != path.end()) {
                std::string cycle;
                for (auto i = start; i != path.end(); ++i) cycle += sourceSymbol(*i) + " -> ";
                errors.push_back(at + "graph inclusion cycle: " + cycle + sourceSymbol(child));
                continue;
            }
            visit(*found->second);
        }
        path.pop_back();
        included.insert(graph.name);
    };
    visit(*graphs.at(selected));
    std::erase_if(program.items, [&](const TopLevel& item) {
        const auto* graph = as<TopLevelGraph>(item);
        return graph && !included.count(graph->name);
    });
}

// Keep the existing symbol for a single implementation. With several,
// distinguish every index member by the index, including a write's first
// argument and a slice's lower bound.
void qualifyIndexMembers(Arena& arena, Program& program) {
    OrderedMap<std::string, size_t> counts;
    for (const auto& item : program.items) {
        const auto* impl = as<TopLevelImpl>(item);
        if (impl && impl->traitName && substringAfterLast(*impl->traitName, "__") == "Index") counts.getOrPut(impl->typeName, 0)++;
    }
    for (auto& item : program.items) {
        const auto* impl = as<TopLevelImpl>(item);
        if (!impl || !impl->traitName || substringAfterLast(*impl->traitName, "__") != "Index" || *counts.get(impl->typeName) < 2) continue;
        TopLevelImpl copy = *impl;
        std::string key = impl->traitArgs.empty() ? "Int" : toString(impl->traitArgs.front());
        for (auto& method : copy.methods) {
            if (method.name == "oper[]" || method.name == "oper[]=" || method.name == "oper[:]") method.name += "@" + key;
        }
        item = make(arena, std::move(copy));
    }
}

bool hasHardErrors(const std::vector<std::string>& errors) {
    for (const std::string& e : errors) {
        if (!startsWith(e, "warning:")) return true;
    }
    return false;
}

}  // namespace

SemanticResult analyze(Arena& arena, const Program& program, const OrderedMap<std::string, std::string>& defines, Stop stopAfter,
                       const UserCode* userCode, bool retainSemanticFacts, bool keepRuntimeCalls) {
    SemanticResult result;
    result.table = std::make_shared<SymbolTable>();
    SymbolTable& table = *result.table;
    table.semanticFacts.enabled = retainSemanticFacts;
    table.stability = StabilityRecorder(userCode);
    std::vector<std::string>& allErrors = result.errors;

    // CLI `-D NAME=VAL` overrides, as compile-time literals merged into the top-level constants.
    OrderedMap<std::string, Expr> defineExprs;
    for (const auto& [name, raw] : defines) {
        std::string v = trim(raw);
        Expr value;
        if (v == "true") {
            value = make(arena, ExprBoolLiteral{true, 0, 0});
        } else if (v == "false") {
            value = make(arena, ExprBoolLiteral{false, 0, 0});
        } else if (std::optional<int32_t> i = toIntOrNull(v, 10)) {
            value = make(arena, ExprIntLiteral{(int64_t)*i, 0, 0});
        } else {
            value = make(arena, ExprStringLiteral{v, 0, 0});
        }
        defineExprs.set(name, value);
    }

    // Pass 0: an implementation's target declares parameters; a type written there is refused.
    std::vector<std::string> targetErrors = ImplParameterAligner::typesWrittenAsParameters(program);
    if (!targetErrors.empty()) {
        allErrors.insert(allErrors.end(), targetErrors.begin(), targetErrors.end());
        result.program = program;
        return result;
    }
    // An implementation written with its own parameter names is typed by its pack's.
    Program currentProgram = ImplParameterAligner::align(arena, program);
    CtfeEvaluator topLevelCtfe(arena, table);
    CtfeEvaluator::CtfeResult topResult = topLevelCtfe.evaluateTopLevel(currentProgram);
    allErrors.insert(allErrors.end(), topResult.errors.begin(), topResult.errors.end());
    if (hasHardErrors(topResult.errors)) {
        result.program = currentProgram;
        return result;
    }
    currentProgram = topResult.program;
    result.program = currentProgram;
    if (stopAfter == Stop::TopLevel) return result;
    selectGraph(arena, currentProgram, allErrors);
    if (hasHardErrors(allErrors)) return result;
    // What `inject` answers is built by functions, checked as any other is.
    currentProgram = Definitions::expand(arena, currentProgram, table.definitions);
    qualifyIndexMembers(arena, currentProgram);
    result.program = currentProgram;

    // Pass 1: symbol collection - every declaration registered, so forward references work.
    std::vector<std::string> collectErrors = SymbolCollector::collect(arena, currentProgram, table);
    allErrors.insert(allErrors.end(), collectErrors.begin(), collectErrors.end());
    result.collected = true;
    if (!collectErrors.empty() || stopAfter == Stop::Collect) return result;
    // The calls folded before any symbol existed answer for their arguments now.
    std::vector<std::string> earlyRefusals = topLevelCtfe.refusalsOfEarlyFolds(currentProgram);
    allErrors.insert(allErrors.end(), earlyRefusals.begin(), earlyRefusals.end());
    if (!earlyRefusals.empty()) return result;

    // Top-level compile-time constants were folded out before collection; keep them visible in bodies.
    OrderedMap<std::string, Expr> topLevelConstants = topLevelCtfe.topLevelConstants;
    for (const auto& [name, value] : defineExprs) topLevelConstants.set(name, value);

    // Pass 2: a `@SignatureOnly` function may not be reached from a `@DeclaresAccess` body.
    std::vector<std::string> accessErrors = SignatureAccessChecker::check(currentProgram);
    allErrors.insert(allErrors.end(), accessErrors.begin(), accessErrors.end());
    if (!accessErrors.empty()) return result;

    // Pass 3: the CTCE fixed-point loop - fold until the AST stops changing.
    int32_t iteration = 0;
    while (iteration < MAX_CTFE_ITERATIONS) {
        iteration++;
        CtfeEvaluator ctfe(arena, table);
        ctfe.keepRuntimeCalls = keepRuntimeCalls;
        ctfe.seedConstants = topLevelConstants;
        ctfe.seedConstantTypes = topLevelCtfe.topLevelConstantTypes;
        CtfeEvaluator::CtfeResult ctfeResult = ctfe.evaluate(currentProgram);
        allErrors.insert(allErrors.end(), ctfeResult.errors.begin(), ctfeResult.errors.end());
        if (hasHardErrors(ctfeResult.errors)) return result;
        currentProgram = ctfeResult.program;
        result.program = currentProgram;
        if (!ctfeResult.changed) break;
    }
    result.ctfeIterations = iteration;
    // The symbol table took the parameter and field defaults before they were folded, and
    // a member's call or a construction fills its defaults from there: fold them as the
    // declarations' were.
    CtfeEvaluator recordedDefaults(arena, table);
    recordedDefaults.seedConstants = topLevelConstants;
    recordedDefaults.seedConstantTypes = topLevelCtfe.topLevelConstantTypes;
    recordedDefaults.foldRecordedDefaults(currentProgram);
    if (stopAfter == Stop::Ctfe) return result;

    // Type resolution + inference, on the CTCE-stabilized AST.
    TypeResolver typeResolver(arena, table);
    std::vector<std::string> typeErrors = typeResolver.resolve(currentProgram);
    for (const auto& [i, owner] : typeResolver.errorOwners) result.errorOwners.emplace(allErrors.size() + i, owner);
    result.typesReached = true;
    if (!typeResolver.tupleDemands.empty()) {
        // Nothing past this point can be trusted until the shapes exist.
        allErrors.insert(allErrors.end(), typeErrors.begin(), typeErrors.end());
        for (const auto& [key, shape] : typeResolver.tupleDemands) result.tupleDemands.push_back(shape);
        return result;
    }
    // Every written generic type and generic call against its declared bounds;
    // reported with the resolver's own findings, which it adds to.
    std::vector<std::string> boundErrors = BoundChecker::check(arena, currentProgram, table);
    if (!typeErrors.empty() || !boundErrors.empty()) {
        allErrors.insert(allErrors.end(), typeErrors.begin(), typeErrors.end());
        for (const std::string& e : boundErrors) {
            bool seen = false;
            for (const std::string& t : typeErrors) seen = seen || t == e;
            if (!seen) allErrors.push_back(e);
        }
        result.unresolvedSymbols = typeResolver.unresolved;
        for (const auto& [key, qualifier] : typeResolver.redundantQualifiers) result.redundantVariantQualifiers.push_back(qualifier);
        return result;
    }

    if (std::vector<std::string> copyErrors = typeResolver.makeTypedCopies(); !copyErrors.empty()) {
        allErrors.insert(allErrors.end(), copyErrors.begin(), copyErrors.end());
        return result;
    }

    if (iteration >= MAX_CTFE_ITERATIONS) {
        allErrors.push_back("CTCE stabilization did not converge after " + std::to_string(MAX_CTFE_ITERATIONS) + " iterations");
        return result;
    }
    for (const auto& [key, qualifier] : typeResolver.redundantQualifiers) result.redundantVariantQualifiers.push_back(qualifier);
    if (stopAfter == Stop::Types) return result;

    // Pass 4: alloc / drop analysis - with types fully resolved, ownership and liveness.
    std::vector<std::string> allocErrors = AllocDropAnalyzer::analyze(currentProgram);
    allErrors.insert(allErrors.end(), allocErrors.begin(), allocErrors.end());

    // Pass 5: effect checking - generated functions carry effects too.
    EffectChecker::EffectResult effectResult = EffectChecker::check(currentProgram);
    allErrors.insert(allErrors.end(), effectResult.errors.begin(), effectResult.errors.end());
    result.effects = std::move(effectResult.effects);
    result.program.items.insert(result.program.items.end(), typeResolver.typedCopies.begin(), typeResolver.typedCopies.end());
    return result;
}

}  // namespace SemanticPipeline
}  // namespace azora
