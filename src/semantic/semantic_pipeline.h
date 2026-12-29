// The semantic pipeline. analyze() runs the passes in order and returns at the
// first point that stops the analysis; [stopAfter] ends it at one of the points the recorded cases dump ([Stop]).
#pragma once

#include "base/ordered.h"
#include "frontend/ast.h"
#include "semantic/effect_checker.h"
#include "semantic/symbol_table.h"

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace azora {

enum class SemanticSymbolNamespace : uint8_t { FUNCTION, VALUE };

/** Exact source occurrence retained by semantic name resolution for tooling. */
struct SemanticUnresolvedSymbol {
    std::string internalName;
    std::string sourceName;
    SemanticSymbolNamespace namespace_ = SemanticSymbolNamespace::FUNCTION;
    int32_t line = 0;
    int32_t column = 0;
    int32_t length = 0;
    std::string renderedMessage;
    /** How the program could have named what was meant (`Const::five`). */
    std::vector<std::string> scopeAlternatives;
};

/** A compiler-proven `Type.Case` occurrence whose expected type permits `.Case`. */
struct SemanticRedundantVariantQualifier {
    std::string qualifier;
    std::string variant;
    int32_t line = 0;
    int32_t column = 0;
    /** Source length of `Type.`. */
    int32_t length = 0;
};

struct SemanticResult {
    Program program;
    std::shared_ptr<SymbolTable> table;
    /** The per-function effect classifications from EffectChecker. */
    std::vector<EffectChecker::EffectInfo> effects;
    std::vector<std::string> errors;
    /** The declaration being resolved when each diagnostic was issued. */
    std::unordered_map<size_t, std::string> errorOwners;
    /** Whether SymbolCollector ran (the table holds the program's declarations). */
    bool collected = false;
    /** How many CTCE iterations ran, as type resolution saw it. */
    int32_t ctfeIterations = 0;
    /** Whether type resolution ran (the result carries its findings). */
    bool typesReached = false;
    std::vector<SemanticUnresolvedSymbol> unresolvedSymbols;
    std::vector<SemanticRedundantVariantQualifier> redundantVariantQualifiers;
    /**
     * Tuple shapes whose `Tuple` impl members were asked for before they were
     * specialized. Non-empty means analysis must run again once they are.
     */
    std::vector<std::vector<TypeRef>> tupleDemands;
};

namespace SemanticPipeline {

/** Where the analysis may stop, in pipeline order. */
enum class Stop : uint8_t {
    /** After ImplParameterAligner and the top-level CtfeEvaluator pass. */
    TopLevel,
    /** After SymbolCollector. */
    Collect,
    /** After SignatureAccessChecker and the CTCE fixed-point loop. */
    Ctfe,
    /** After TypeResolver and BoundChecker, and the convergence check. */
    Types,
    /** The whole pipeline. */
    All,
};

/** The default bound on CTCE iterations. */
inline constexpr int32_t MAX_CTFE_ITERATIONS = 100;

/** [userCode]: the analyzed unit's own declarations; with them, what its members resolve to is recorded (StabilityRecorder). */
SemanticResult analyze(Arena& arena, const Program& program, const OrderedMap<std::string, std::string>& defines, Stop stopAfter,
                       const UserCode* userCode = nullptr, bool retainSemanticFacts = false, bool keepRuntimeCalls = false);

}  // namespace SemanticPipeline
}  // namespace azora
