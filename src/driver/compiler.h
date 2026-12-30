// The compilation driver: from source through semantic analysis, IR
// generation and optimization to the target backends, and the same analysis for
// tooling, which stops before IR and reports structured diagnostics and
// semantic facts instead.
#pragma once

#include "base/ordered.h"
#include "diagnostics/analysis.h"
#include "diagnostics/diagnostics.h"
#include "diagnostics/source_model.h"
#include "frontend/ast.h"
#include "ir/ir.h"
#include "semantic/semantic_facts.h"
#include "semantic/semantic_pipeline.h"
#include "semantic/stability.h"
#include "stdlib/stdlib_injector.h"

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace azora {

struct InterfaceContext;

/** The front half's outcome: the program to analyze, or the Failure's errors. */
struct FrontendResult {
    std::optional<Program> program;
    std::vector<std::string> errors;
    /** A Failure's structured diagnostics, where its pass reports them: an unresolved spec, decorator or type. */
    std::vector<AzoraDiagnostic> diagnostics;
    /** The program as parsed, before debug instrumentation and libraries. */
    std::optional<Program> written;
    /** The injector whose arena the injected declarations live in. */
    std::shared_ptr<StdlibInjector> libraries;
    /** Library declarations injected whether or not the program names them, as (module, name). */
    std::vector<std::pair<std::string, std::string>> rootDeclarations;
    /** The validated program, before descriptor fields and inferred type arguments are added. */
    std::optional<Program> ast;
    /** What the unit wrote itself, read before libraries join it. */
    std::shared_ptr<UserCode> userCode;
    /** The stability marks of the program as first injected, and the uses it writes by name. */
    StabilityIndex writtenIndex;
    std::vector<StabilityUse> writtenUses;
};

/** Semantic analysis of what the frontend produced, with the warnings it implies. */
struct SemanticStage {
    /** None when specializing tuples for a second analysis failed. */
    std::optional<SemanticResult> semantic;
    /** Why specializing tuples failed. */
    std::vector<std::string> errors;
    /** Analysis warnings, uses of deprecated (or, when asked, experimental) declarations, skipped libraries. */
    std::vector<std::string> warnings;
};

/** One unit analyzed for tooling: what a compile would report, as structured diagnostics, and the semantic facts. */
struct SourceAnalysis {
    bool success = false;
    std::vector<std::string> errors;
    std::vector<std::string> warnings;
    std::vector<AzoraDiagnostic> diagnostics;
    SemanticFacts semanticFacts;
    /** The analyzed program, when analysis succeeded. */
    std::optional<Program> program;
    /** The injector whose arena the program's library declarations live in. */
    std::shared_ptr<StdlibInjector> libraries;
};

/** compileLegacy through IR: the lowered and optimized programs, or the Failure's errors. */
struct IrResult {
    /** Additional files named by diagnostic spans, retained even on compilation failure. */
    OrderedMap<std::string, SourceUnit> diagnosticSources;
    /** Diagnostics in error order when the front end has precise spans. */
    std::vector<AzoraDiagnostic> diagnostics;
    /** The analyzed program the IR was generated from. */
    std::optional<Program> ast;
    /** The injector whose arena the library declarations of [ast] live in. */
    std::shared_ptr<StdlibInjector> libraries;
    std::optional<IrProgram> ir;
    std::optional<IrProgram> optimizedIr;
    std::vector<std::string> errors;
    /** Analysis warnings, uses of deprecated (or, when asked, experimental) declarations, skipped libraries. */
    std::vector<std::string> warnings;
    /** Each export's name -> the IR function it names. */
    OrderedMap<std::string, std::string> exported;
};

/** The outputs a compile generates; generating one nobody reads only costs time. */
struct CompileTargets {
    bool llvm = true;
    bool wasm = false;
    /** Prepare the target's IR now, but let the caller generate code after adapting it. */
    bool deferCodegen = false;
};

/** A whole compile: the Failure's errors, or the warnings, the requested targets' text and the IR it came from. */
struct CompileResult {
    /** Additional files named by diagnostic spans, retained even on compilation failure. */
    OrderedMap<std::string, SourceUnit> diagnosticSources;
    std::vector<AzoraDiagnostic> diagnostics;
    /** Human-readable diagnostics for a CLI entry file. Tooling keeps the original messages. */
    std::vector<std::string> messages(const std::string& path, const std::string& source) const;
    bool success = false;
    std::vector<std::string> errors;
    std::vector<std::string> warnings;
    /** The WebAssembly text; empty when not requested or the target reported an error. */
    std::string wasm;
    /** The LLVM module text; empty when not requested or the target reported an error. */
    std::string llvm;
    /** Target -> why it has no output for this program. */
    OrderedMap<std::string, std::string> backendErrors;
    /** The analyzed program the IR was generated from. */
    std::optional<Program> ast;
    /** The injector whose arena the library declarations of [ast] live in. */
    std::shared_ptr<StdlibInjector> libraries;
    std::optional<IrProgram> ir;
    std::optional<IrProgram> optimizedIr;
    OrderedMap<std::string, std::string> exported;
};

struct Compiler {
    explicit Compiler(std::vector<LibrarySource> librarySources = {}, OrderedSet<std::string> exports = {},
                      std::vector<SourceUnit> analysisSources = {});

    /** The library sources less GPU modules: those go to the GPU compiler, not the library set. */
    std::vector<LibrarySource> librarySources;
    /** Functions a library build exports: reachability roots like `main`. */
    OrderedSet<std::string> exports;
    /** When watching, record declarations and keep ordinary calls dispatchable at runtime. */
    std::vector<std::string>* watchDeclarations = nullptr;
    /** What compile generates beside the IR. */
    CompileTargets targets;
    /** Whether the unit's tests are compiled, with what its test scopes declare for them. */
    bool tests = true;
    /** Fails a compile that has warnings, with the warnings as its errors. */
    bool warningsAsErrors = false;
    /** The workspace an analysis reads: semantic facts locate declarations in these sources as written. */
    std::vector<SourceUnit> analysisSources;

    /** The unit a compile of source text names: `memory-main`. */
    static SourceUnit memoryUnit(const std::string& source);

    /**
     * The compile up to the first semantic analysis, for [unit]. A [context]
     * set by a PackageBuild compiles the packages alone or marks what a package
     * interface precompiled (see InterfaceContext). [backends]: the IR goes on
     * to LLVM or WebAssembly, which write real numbers through std.core.
     */
    FrontendResult frontend(Arena& arena, const SourceUnit& unit, bool debug = false,
                            const OrderedMap<std::string, std::string>& defines = {}, InterfaceContext* context = nullptr,
                            bool backends = false);
    FrontendResult frontend(Arena& arena, const std::string& source, bool debug = false,
                            const OrderedMap<std::string, std::string>& defines = {});

    /** Semantic analysis of [front], analyzing again once tuples are specialized for what it used them on. */
    SemanticStage semantics(Arena& arena, const FrontendResult& front, const OrderedMap<std::string, std::string>& defines,
                            bool reportExperimental, bool reportUnreachableLibraryWarnings, bool retainSemanticFacts,
                            InterfaceContext* context = nullptr);

    /** Compiles on through semantic analysis to the optimized IR (release by default). */
    IrResult lower(Arena& arena, const std::string& source, bool release = true, bool debug = false,
                   const OrderedMap<std::string, std::string>& defines = {}, bool reportExperimental = false,
                   InterfaceContext* context = nullptr);

    /**
     * [unit] analyzed for tooling, without IR or a backend: its diagnostics,
     * located in [unit], and what resolution proved about it.
     */
    SourceAnalysis analyzeSource(Arena& arena, const SourceUnit& unit, bool warningsAsErrors,
                                 const OrderedMap<std::string, std::string>& defines, bool reportUnreachableLibraryWarnings,
                                 bool reportExperimental);

    /**
     * Analyzes immutable source snapshots without running a backend: each root
     * as a program, the other sources as its libraries. [arena] holds the
     * snapshot's program and must outlive it.
     */
    AnalysisSnapshot analyze(Arena& arena, const AnalysisRequest& request);

    /** The whole compile with the LLVM backend (release by default). */
    CompileResult compile(Arena& arena, const std::string& source, bool release = true, bool debug = false,
                          const OrderedMap<std::string, std::string>& defines = {}, bool reportExperimental = false,
                          InterfaceContext* context = nullptr);

    /**
     * Compiles [source] for a PackageBuild: the packages alone, a program on
     * their interface, or the whole program reporting what it reached - as
     * [context] says. Only the LLVM target is generated.
     */
    CompileResult compileWithContext(Arena& arena, const std::string& source, const OrderedMap<std::string, std::string>& defines,
                                     bool release, InterfaceContext& context);

    /**
     * Each requested export's IR function: the program's own by its name, or a sibling module's,
     * whose IR name is qualified and which the library is then given under the plain name. Also
     * why any cannot be called through the C ABI.
     */
    std::pair<OrderedMap<std::string, std::string>, std::vector<std::string>> resolveExports(const IrProgram& ir) const;
};

}  // namespace azora
