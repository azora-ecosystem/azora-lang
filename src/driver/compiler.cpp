// The compilation driver (see compiler.h).
#include "driver/compiler.h"

#include "backend/llvm_codegen.h"
#include "backend/llvm_units.h"
#include "backend/wasm_codegen.h"
#include "driver/package_interface.h"
#include <algorithm>
#include <unordered_set>

#include "base/failure.h"
#include "base/text.h"
#include "diagnostics/diagnostics.h"
#include "diagnostics/import_edit_planner.h"
#include "diagnostics/legacy_diagnostic_adapter.h"
#include "frontend/ast_validator.h"
#include "frontend/callback_impl_normalizer.h"
#include "frontend/debug_instrumenter.h"
#include "frontend/lexer.h"
#include "frontend/macro_expander.h"
#include "frontend/parser.h"
#include "frontend/test_scopes.h"
#include "gpu/gpu_module.h"
#include "ir/ir_type.h"
#include "semantic/comparison_deriver.h"
#include "semantic/front_rewrites.h"
#include "semantic/program_passes.h"
#include "semantic/reflect_deco_expander.h"
#include "semantic/serialization_deriver.h"
#include "semantic/variadic_monomorphizer.h"
#include "ir/ir_generator.h"
#include "ir/mangling.h"
#include "ir/ir_optimizer.h"
#include "semantic/inline_callables.h"
#include "semantic/semantic_pipeline.h"
#include "stdlib/az_stdlib.h"

namespace azora {

namespace {

FrontendResult failure(std::vector<std::string> errors) {
    FrontendResult result;
    result.errors = std::move(errors);
    return result;
}

/**
 * Whether [error] is one a pass reports as an error line: an IllegalState
 * failure, and with [arguments] an IllegalArgument one (malformed number text
 * included).
 */
bool caught(const CompileFailure& error, bool arguments) {
    return error.kind == FailureKind::IllegalState ||
           (arguments && (error.kind == FailureKind::IllegalArgument || error.kind == FailureKind::NumberFormat));
}

/** The span of [length] UTF-16 units at the one-based [line] and [column] of [source]: the text's start when that is not in it. */
SourceSpan sourceSpan(const SourceUnit& source, int32_t line, int32_t column, int32_t length) {
    StringLineIndex lineIndex(source.text);
    int32_t start = lineIndex.offset(SourcePosition::of(std::max(line - 1, 0), std::max(column - 1, 0))).value_or(0);
    return SourceSpan::of(source.id, start, std::min(start + length, (int32_t)lineIndex.text.size()));
}

/** An undefined name as a diagnostic, with the import that makes it nameable when a module provides it. */
AzoraDiagnostic undefinedSymbolDiagnostic(const SourceUnit& source, const std::string& name, int32_t line, int32_t column, int32_t length,
                                          SymbolNamespace ns, const std::optional<std::string>& providerModule,
                                          std::vector<SymbolCandidate> candidates = {}) {
    SourceSpan span = sourceSpan(source, line, column, length);
    std::vector<DiagnosticFix> fixes;
    if (providerModule) {
        if (std::optional<PlannedImportEdit> edit = ImportEditPlanner::plan(source.text, *providerModule, name)) {
            std::u16string text = decodeWtf8(source.text);
            SourceSpan editSpan = SourceSpan::of(source.id, edit->start, edit->endExclusive);
            DiagnosticFix fix;
            fix.id = "import-" + *providerModule + "-" + name;
            fix.title = "Import '" + name + "' from '" + *providerModule + "'";
            fix.applicability = FixApplicability::MACHINE_APPLICABLE;
            fix.preferred = true;
            std::string expected = encodeUtf8(std::u16string_view(text).substr((size_t)edit->start, (size_t)(edit->endExclusive - edit->start)));
            fix.edits = {SourceEdit{source.id, editSpan, edit->replacement, expected, source.version}};
            fixes.push_back(std::move(fix));
        }
    }
    UndefinedSymbol detail;
    detail.symbol = name;
    detail.namespace_ = ns;
    detail.providerModule = providerModule;
    detail.candidates = std::move(candidates);
    LabeledSpan primary{span, std::string(providerModule ? "not imported here" : "not found here")};
    return Diagnostics::undefinedSymbol(std::move(detail), std::move(primary), std::move(fixes));
}

/** A `Type.Case` whose expected type permits `.Case`, with the version-checked edit that writes it so. */
AzoraDiagnostic redundantVariantQualifierDiagnostic(const SourceUnit& source, const SemanticRedundantVariantQualifier& occurrence) {
    SourceSpan span = sourceSpan(source, occurrence.line, occurrence.column, occurrence.length);
    DiagnosticFix fix;
    fix.id = "use-inferred-variant-" + str(occurrence.line) + "-" + str(occurrence.column);
    fix.title = "Use inferred variant '." + occurrence.variant + "'";
    fix.applicability = FixApplicability::MACHINE_APPLICABLE;
    fix.preferred = true;
    fix.edits = {SourceEdit{source.id, span, ".", occurrence.qualifier + ".", source.version}};
    return Diagnostics::redundantVariantQualifier(occurrence.qualifier, occurrence.variant,
                                                  LabeledSpan{span, "the surrounding context already supplies this type"}, {fix});
}

/** The detail of an unresolved name: a scope member of that name it most plausibly meant, else the module to import. */
UndefinedSymbol undefinedOf(const SemanticUnresolvedSymbol& issue, StdlibInjector& libraries, const Program& program) {
    // The program's own scope members first, then one an imported module declares; a module to import
    // is offered only when there is neither.
    std::vector<std::string> alternatives = issue.scopeAlternatives;
    if (alternatives.empty() && issue.sourceName == issue.internalName) alternatives = libraries.importedScopeMembers(issue.sourceName, program);
    UndefinedSymbol detail;
    detail.symbol = issue.sourceName;
    detail.namespace_ = issue.namespace_ == SemanticSymbolNamespace::FUNCTION ? SymbolNamespace::FUNCTION : SymbolNamespace::VALUE;
    if (alternatives.empty()) detail.providerModule = libraries.moduleOf(issue.internalName);
    for (const std::string& alternative : alternatives) detail.candidates.push_back(SymbolCandidate{alternative, std::nullopt});
    return detail;
}

/** The unresolved names, each once per namespace, name and place. */
std::vector<const SemanticUnresolvedSymbol*> distinctIssues(const std::vector<SemanticUnresolvedSymbol>& issues) {
    std::vector<const SemanticUnresolvedSymbol*> out;
    OrderedSet<std::string> seen;
    for (const SemanticUnresolvedSymbol& issue : issues) {
        std::string key = std::string(issue.namespace_ == SemanticSymbolNamespace::FUNCTION ? "FUNCTION" : "VALUE") + "\n" + issue.internalName + "\n" +
                          str(issue.line) + "\n" + str(issue.column);
        if (seen.add(key)) out.push_back(&issue);
    }
    return out;
}

/** [errors] with each unresolved name's message rendered as its diagnostic's summary. */
std::vector<std::string> renderedErrors(const std::vector<std::string>& errors, const std::vector<const SemanticUnresolvedSymbol*>& issues,
                                        const std::vector<UndefinedSymbol>& details) {
    OrderedMap<std::string, std::string> renderedByMessage;
    for (size_t i = 0; i < issues.size(); i++) {
        renderedByMessage.set(issues[i]->renderedMessage, "line " + str(issues[i]->line) + ": " + DiagnosticRenderer::summary(details[i]));
    }
    std::vector<std::string> out;
    for (const std::string& e : errors) {
        const std::string* rendered = renderedByMessage.get(e);
        out.push_back(rendered ? *rendered : e);
    }
    return out;
}

/** A failure line for [diagnostic] on [line]: `line N: <summary>`. */
std::string renderedLine(int32_t line, const AzoraDiagnostic& diagnostic) { return "line " + str(line) + ": " + DiagnosticRenderer::summary(diagnostic); }

}  // namespace

Compiler::Compiler(std::vector<LibrarySource> sources, OrderedSet<std::string> exports, std::vector<SourceUnit> analysisSources)
    : exports(std::move(exports)), analysisSources(std::move(analysisSources)) {
    for (LibrarySource& source : sources) {
        if (!GpuModule::isGpuSource(source.source)) librarySources.push_back(std::move(source));
    }
}

namespace {

/**
 * [item] as compiling the packages alone keeps it: an import of what is not
 * one of [programModules] (the program's own), and nothing else.
 */
std::optional<TopLevel> packageImports(Arena& arena, const TopLevel& item, const OrderedSet<std::string>& programModules) {
    const TopLevelUseImport* use = as<TopLevelUseImport>(item);
    if (!use) return std::nullopt;
    auto programs = [&](const std::string& path) {
        for (const std::string& module : programModules) {
            if (path == module || startsWith(path, module + ".") || startsWith(path, module + "::")) return true;
        }
        return false;
    };
    std::vector<ImportSpec> leaves;
    std::function<void(const ImportSpec&)> collect = [&](const ImportSpec& spec) {
        if (spec.selector.kind == SelectorKind::Group) {
            for (const ImportSpec& member : spec.selector.members) collect(member);
        } else {
            leaves.push_back(spec);
        }
    };
    for (const ImportSpec& spec : use->specs) collect(spec);
    bool any = false;
    for (const ImportSpec& leaf : leaves) any = any || programs(leaf.path);
    if (!any) return item;
    std::vector<ImportSpec> kept;
    for (const ImportSpec& leaf : leaves) {
        if (!programs(leaf.path)) kept.push_back(leaf);
    }
    if (kept.empty()) return std::nullopt;
    TopLevelUseImport copy = *use;
    copy.specs = std::move(kept);
    return TopLevel(make(arena, std::move(copy)));
}

/** On a package interface, what it compiled is marked so analysis and code generation leave those bodies alone. */
Program precompiledMarked(Arena& arena, const Program& program, InterfaceContext* context) {
    if (!context || !context->use) return program;
    OrderedSet<std::string> lowered;
    for (const auto& [name, _] : context->use->lowered) lowered.add(name);
    auto [marked, names] = PackageInterface::mark(arena, program, lowered);
    for (const std::string& name : names) context->marked.add(name);
    return marked;
}

}  // namespace

SourceUnit Compiler::memoryUnit(const std::string& source) {
    return SourceUnit{"memory-main", "azora-memory:/main.az", "<memory>", source, std::nullopt, SourceKind::VIRTUAL};
}

FrontendResult Compiler::frontend(Arena& arena, const std::string& source, bool debug, const OrderedMap<std::string, std::string>& defines) {
    return frontend(arena, memoryUnit(source), debug, defines);
}

FrontendResult Compiler::frontend(Arena& arena, const SourceUnit& unit, bool debug,
                                  const OrderedMap<std::string, std::string>& defines, InterfaceContext* context, bool backends) {
    const InterfaceContext::Packages* packages = context && context->packages ? &*context->packages : nullptr;
    const std::string& source = unit.text;
    // Clear per-compilation state
    Parser::resetFragmentMacros();
    IrTypes::aliases().clear();

    std::shared_ptr<StdlibInjector> libraries;
    try {
        libraries = StdlibInjector::create(librarySources, defines, tests, watchDeclarations);
    } catch (const CompileFailure& error) {
        // An unusable standard library is something the user can fix: a Failure, not a crash.
        if (!caught(error, true)) throw;
        return failure({error.message});
    }
    // Declarations injected whether or not the program names them. They belong to this
    // compilation, not to the injector, which other compilations in the process share.
    std::vector<std::pair<std::string, std::string>> rootDeclarations;
    if (packages) {
        libraries->shadowedByProgram = packages->shadowed;
        libraries->foreignToProgram = packages->foreignSymbols;
        rootDeclarations = packages->roots;
    }
    // LLVM and WebAssembly write every Float and Double through these core functions (the
    // interpreter has its own). Whether a program writes a real as text only type resolution
    // can tell, so they come whenever a backend follows; the IR keeps them where a real is reached.
    if (backends) {
        rootDeclarations.emplace_back("std.core", Intrinsics::DOUBLE_TEXT);
        rootDeclarations.emplace_back("std.core", Intrinsics::FLOAT_TEXT);
    }
    auto failed = [&](std::vector<std::string> errors) {
        FrontendResult result = failure(std::move(errors));
        result.libraries = libraries;
        return result;
    };

    // 1-2. Lexer and parser, seeded with the standard library's compile-time bindings.
    Program rawAst;
    try {
        AzStdlib::loadPrograms();
        TypeListEnv lists = AzStdlib::comptimeLists();
        EnumEnv enums = AzStdlib::declaredEnums();
        TypeListScopes scopes = AzStdlib::comptimeListScopes();
        Lexer lexer(source);
        std::vector<Token> tokens;
        try {
            tokens = lexer.tokenize();
        } catch (const CompileFailure& error) {
            if (!caught(error, true)) throw;
            auto result = failed({error.message});
            auto diagnostic = LegacyDiagnosticAdapter::convert(error.message, unit);
            diagnostic.primary.span = SourceSpan::of(unit.id, lexer.start, lexer.current);
            result.diagnostics.push_back(std::move(diagnostic));
            return result;
        }
        Parser parser(arena, std::move(tokens), &lists, &enums, false, &scopes);
        try {
            rawAst = parser.parse(watchDeclarations);
        } catch (const CompileFailure& error) {
            if (!caught(error, true)) throw;
            auto result = failed({error.message});
            auto diagnostic = LegacyDiagnosticAdapter::convert(error.message, unit);
            if (parser.current >= 0 && parser.current < (int)parser.tokens.size()) {
                const Token& token = parser.tokens[parser.current];
                if (token.line == LegacyDiagnosticAdapter::sourceLine(error.message) && startsWith(error.message, "Unexpected token")) {
                    diagnostic.primary.span = sourceSpan(unit, token.line, token.column, u16len(token.lexeme));
                }
            }
            result.diagnostics.push_back(std::move(diagnostic));
            return result;
        }
    } catch (const CompileFailure& error) {
        if (!caught(error, true)) throw;
        return failed({error.message});
    }
    if (!tests) rawAst = withoutTests(rawAst);
    // Compiling the packages for a program keeps only the program's imports of
    // them: the names they make nameable are what the packages' declarations
    // are called by (see StdlibInjector).
    if (packages) {
        std::vector<TopLevel> items;
        for (const TopLevel& item : rawAst.items) {
            if (std::optional<TopLevel> kept = packageImports(arena, item, packages->programModules)) items.push_back(*kept);
        }
        rawAst.items = std::move(items);
    }

    // 2a. Debug builds: instrument statements with `__dbg(line)` markers.
    Program parsed = debug ? DebugInstrumenter::instrument(arena, rawAst) : rawAst;
    // What this unit wrote itself, before libraries and generated members join it: only its
    // own uses of deprecated declarations are reported.
    auto userCode = std::make_shared<UserCode>(UserCode::of(rawAst));

    // 2a-0 .. 2a-ter. The library checks, in pipeline order.
    if (std::vector<std::string> errors = libraries->unusableLibraries(parsed); !errors.empty()) return failed(errors);
    if (std::vector<std::string> errors = libraries->validateImports(parsed); !errors.empty()) return failed(errors);
    if (std::vector<std::string> errors = libraries->validateModuleCycles(parsed); !errors.empty()) return failed(errors);
    std::vector<UnresolvedContractAccess> contracts = libraries->unresolvedContracts(parsed);
    if (!contracts.empty()) {
        std::vector<std::string> errors;
        std::vector<AzoraDiagnostic> diagnostics;
        for (const UnresolvedContractAccess& access : contracts) {
            diagnostics.push_back(undefinedSymbolDiagnostic(unit, access.name, access.line, access.column, access.length,
                                                            SymbolNamespace::SPEC_OR_DECORATOR, access.module));
            errors.push_back(renderedLine(access.line, diagnostics.back()));
        }
        FrontendResult result = failed(errors);
        result.diagnostics = std::move(diagnostics);
        return result;
    }
    TypeAccessValidation typeAccess = libraries->validateTypeAccess(parsed);
    if (!typeAccess.unresolved.empty() || !typeAccess.errors.empty()) {
        std::vector<std::string> errors;
        std::vector<AzoraDiagnostic> diagnostics;
        for (const UnresolvedTypeAccess& access : typeAccess.unresolved) {
            diagnostics.push_back(undefinedSymbolDiagnostic(unit, access.name, access.line, access.column, access.length, SymbolNamespace::TYPE,
                                                            access.module));
            errors.push_back(renderedLine(access.line, diagnostics.back()));
        }
        errors.insert(errors.end(), typeAccess.errors.begin(), typeAccess.errors.end());
        for (const std::string& error : typeAccess.errors) diagnostics.push_back(LegacyDiagnosticAdapter::convert(error, unit));
        FrontendResult result = failed(errors);
        result.diagnostics = std::move(diagnostics);
        return result;
    }
    if (std::vector<std::string> errors = libraries->validateImplPackDeclarations(parsed); !errors.empty()) return failed(errors);
    if (std::vector<std::string> errors = libraries->validatePrivateAccess(parsed); !errors.empty()) return failed(errors);

    // 2b. Standard library: append the declarations the program references.
    Program initiallyInjected = ScopeQualifiedImplTargets::resolve(
        arena, SpecDefaults::apply(arena, CallbackImplNormalizer::normalize(
                                              arena, SpecAliases::expand(arena, libraries->inject(parsed, exports, rootDeclarations)))));
    if (!libraries->ambiguousUses.empty()) return failed(libraries->ambiguousUses.items);
    // Uses written by name are read now, while every call is still the call that was written.
    StabilityIndex writtenIndex = StabilityIndex::of(initiallyInjected);
    std::vector<StabilityUse> writtenUses = WrittenUses::collect(initiallyInjected, *userCode, writtenIndex);

    // Decorator derives, comparison derives, casts and Display.
    SerializationDeriver::Result serialization = SerializationDeriver::derive(arena, initiallyInjected);
    if (!serialization.errors.empty()) return failed(serialization.errors);
    ComparisonDeriver::Result comparison = ComparisonDeriver::derive(arena, serialization.program);
    if (!comparison.errors.empty()) return failed(comparison.errors);
    Program casts = CastDeriver::rewrite(arena, comparison.program);
    Program displayed = DisplayDeriver::derive(arena, casts);
    Program injected =
        SpecDefaults::apply(arena, CallbackImplNormalizer::normalize(arena, libraries->inject(displayed, exports, rootDeclarations)));

    // 2b-bis. `inline for X in reflect<*>.withAnnot<D>` loops.
    if (packages) context->enumerating = ReflectDecoExpander::enumerating(injected);
    Program macroExpanded;
    try {
        Program reflected = ReflectDecoExpander::expand(arena, injected);
        // 2c. `meta` macros.
        macroExpanded = MacroExpander::expand(arena, reflected);
    } catch (const CompileFailure& error) {
        if (!caught(error, false)) throw;
        return failed({error.message});
    }

    // 2c-bis. Re-inject what the expansions reference; strip re-added `__infix__` markers.
    Program macroReInjected = CallbackImplNormalizer::normalize(arena, libraries->inject(macroExpanded, exports, rootDeclarations));
    {
        std::vector<std::string> reinjectedInfix;
        bool anyMeta = false;
        for (const TopLevel& item : macroReInjected.items) {
            const TopLevelMeta* meta = as<TopLevelMeta>(item);
            if (!meta) continue;
            anyMeta = true;
            std::string name = removePrefix(meta->name, "__infix__");
            if (name != meta->name) reinjectedInfix.push_back(name);
        }
        if (!reinjectedInfix.empty() || anyMeta) {
            std::vector<TopLevel> items;
            for (const TopLevel& item : macroReInjected.items) {
                if (!is<TopLevelMeta>(item)) items.push_back(item);
            }
            macroReInjected.items = std::move(items);
            for (const std::string& op : reinjectedInfix) macroReInjected.infixOperators.add(op);
        }
    }

    // 2d. Monomorphize, re-inject what type macros referenced, monomorphize again.
    Program monomorphized;
    try {
        Program typeExpanded = VariadicMonomorphizer::monomorphize(arena, InferredTypeArgs::apply(arena, macroReInjected));
        Program typeReInjected = SpecDefaults::apply(
            arena, MacroExpander::expand(arena, CallbackImplNormalizer::normalize(arena, libraries->inject(typeExpanded, exports, rootDeclarations))));
        monomorphized = VariadicMonomorphizer::monomorphize(arena, InferredTypeArgs::apply(arena, typeReInjected));
    } catch (const CompileFailure& error) {
        if (!caught(error, false)) throw;
        return failed({error.message});
    }
    ReturnedVariants::Result returned = ReturnedVariants::resolve(arena, monomorphized);
    if (!returned.errors.empty()) return failed(returned.errors);
    Program ast = returned.program;
    SpecOverloads::qualify(arena, ast);

    // 3. AST validation.
    OrderedMap<std::string, LibraryDecorator> decorators = libraries->libraryDecorators();
    if (std::vector<std::string> errors = AstValidator(&decorators).validate(ast); !errors.empty()) return failed(errors);

    // What the first SemanticPipeline.analyze is handed; on a package interface, with what it precompiled marked.
    FrontendResult result;
    result.program = InferredTypeArgs::apply(arena, Witnesses::addDescriptorFields(arena, precompiledMarked(arena, ast, context)));
    result.libraries = libraries;
    result.rootDeclarations = std::move(rootDeclarations);
    result.ast = ast;
    result.written = rawAst;
    result.userCode = userCode;
    result.writtenIndex = std::move(writtenIndex);
    result.writtenUses = std::move(writtenUses);
    return result;
}

SemanticStage Compiler::semantics(Arena& arena, const FrontendResult& front, const OrderedMap<std::string, std::string>& defines,
                                  bool reportExperimental, bool reportUnreachableLibraryWarnings, bool retainSemanticFacts,
                                  InterfaceContext* context) {
    SemanticStage out;
    StdlibInjector& libraries = *front.libraries;
    SemanticResult semantic = SemanticPipeline::analyze(arena, *front.program, defines, SemanticPipeline::Stop::All, front.userCode.get(),
                                                        retainSemanticFacts, watchDeclarations != nullptr);
    // A tuple's behaviour is specialized for the shapes the program uses it on, which only type
    // resolution can say - so it says, and analysis runs once more with those specializations in place.
    if (!semantic.tupleDemands.empty()) {
        ReturnedVariants::Result specialized = ReturnedVariants::resolve(
            arena, VariadicMonomorphizer::monomorphize(
                       arena, SpecDefaults::apply(arena, CallbackImplNormalizer::normalize(
                                                             arena, libraries.inject(VariadicMonomorphizer::specializeTuples(arena, *front.ast, semantic.tupleDemands),
                                                                                     exports, front.rootDeclarations)))));
        if (!specialized.errors.empty()) {
            out.errors = specialized.errors;
            return out;
        }
        semantic = SemanticPipeline::analyze(arena,
                                             InferredTypeArgs::apply(arena, Witnesses::addDescriptorFields(
                                                                                arena, precompiledMarked(arena, specialized.program, context))),
                                             defines,
                                             SemanticPipeline::Stop::All, front.userCode.get(), retainSemanticFacts, watchDeclarations != nullptr);
    }
    // A use of a deprecated declaration (and, when asked, an experimental one): by name from the
    // program as written, through a value from what type resolution resolved each member to.
    std::vector<StabilityUse> stabilityUses = front.writtenUses;
    for (const StabilityUse& use : semantic.table->stability.uses) stabilityUses.push_back(use);
    std::vector<std::string> stabilityWarnings = StabilityReport::warnings(
        stabilityUses, front.writtenIndex.plus(StabilityIndex::of(semantic.program)), *front.userCode, reportExperimental);
    for (const std::string& e : semantic.errors) {
        if (startsWith(e, "warning:")) out.warnings.push_back(e);
    }
    for (const std::string& w : stabilityWarnings) out.warnings.push_back(w);
    // A library source nothing here imports was skipped rather than fatal; the next file to import it will not compile.
    if (reportUnreachableLibraryWarnings) {
        for (const std::string& notice : libraries.skippedLibraryNotices()) out.warnings.push_back("warning: " + notice);
    }
    out.semantic = std::move(semantic);
    return out;
}

IrResult Compiler::lower(Arena& arena, const std::string& source, bool release, bool debug, const OrderedMap<std::string, std::string>& defines,
                         bool reportExperimental, InterfaceContext* context) {
    IrResult out;
    SourceUnit unit = memoryUnit(source);
    auto libraryUnit = [&](const LibrarySource& file) -> const SourceUnit* {
        if (!out.diagnosticSources.contains(file.path)) {
            out.diagnosticSources.set(file.path, SourceUnit{file.path, file.path, file.path, file.source, {}, SourceKind::WORKSPACE_LIBRARY});
        }
        return out.diagnosticSources.get(file.path);
    };
    FrontendResult front = frontend(arena, unit, debug, defines, context, targets.llvm || targets.wasm);
    if (!front.program) {
        out.diagnostics = std::move(front.diagnostics);
        out.errors = front.errors;
        // A library that did not parse has no declarations to identify its
        // source. Only errors reached by this entry point were reported.
        if (front.libraries && !front.libraries->skipped.empty() && out.diagnostics.empty()) {
            for (const auto& error : out.errors) {
                const SourceUnit* origin = &unit;
                for (const auto& skipped : front.libraries->skipped) {
                    if (skipped.message != error) continue;
                    for (const auto& file : librarySources) {
                        if (file.path == skipped.path) origin = libraryUnit(file);
                    }
                    break;
                }
                out.diagnostics.push_back(LegacyDiagnosticAdapter::convert(error, *origin));
            }
        }
        return out;
    }
    StdlibInjector& libraries = *front.libraries;

    // Phase 2 - semantic analysis.
    SemanticStage stage = semantics(arena, front, defines, reportExperimental, true, false, context);
    if (!stage.semantic) {
        out.errors = stage.errors;
        return out;
    }
    SemanticResult& semantic = *stage.semantic;
    std::vector<std::string> warnings = std::move(stage.warnings);
    bool anyError = false;
    for (const std::string& e : semantic.errors) anyError = anyError || !startsWith(e, "warning:");
    if (anyError) {
        // An unresolved name is rendered as its diagnostic's summary.
        std::vector<const SemanticUnresolvedSymbol*> issues = distinctIssues(semantic.unresolvedSymbols);
        std::vector<UndefinedSymbol> details;
        for (const SemanticUnresolvedSymbol* issue : issues) details.push_back(undefinedOf(*issue, libraries, semantic.program));
        out.errors = renderedErrors(semantic.errors, issues, details);
        // Equal names on one line can have distinct columns. Consume each
        // occurrence once, in the order the resolver reported it.
        OrderedMap<std::string, std::vector<size_t>> byMessage;
        for (size_t i = issues.size(); i > 0; i--) byMessage.getOrPut(issues[i - 1]->renderedMessage, {}).push_back(i - 1);
        for (size_t at = 0; at < semantic.errors.size(); ++at) {
            const auto& error = semantic.errors[at];
            const SourceUnit* origin = &unit;
            if (auto owner = semantic.errorOwners.find(at); owner != semantic.errorOwners.end()) {
                auto found = libraries.injectedSources.find(owner->second);
                if (found != libraries.injectedSources.end()) origin = libraryUnit(librarySources.at(found->second));
            }
            auto* positions = byMessage.get(error);
            if (!positions || positions->empty()) {
                out.diagnostics.push_back(LegacyDiagnosticAdapter::convert(error, *origin));
                continue;
            }
            size_t i = positions->back();
            positions->pop_back();
            const auto& d = details[i];
            out.diagnostics.push_back(undefinedSymbolDiagnostic(*origin, d.symbol, issues[i]->line, issues[i]->column, issues[i]->length,
                                                               d.namespace_, d.providerModule, d.candidates));
        }
        return out;
    }
    if (warningsAsErrors && !warnings.empty()) {
        out.errors = std::move(warnings);
        return out;
    }

    // Phase 3 - IR generation and optimization. A block passed to an `inline` callable is substituted
    // where it was written; done after analysis, so what is spliced has already been checked.
    Program inlined = InlineCallables::apply(arena, semantic.program, *semantic.table, out.errors);
    if (!out.errors.empty()) return out;
    const PackageInterface* use = context ? context->use : nullptr;
    IrGenerator generator(arena, *semantic.table, use ? use->witnesses : std::vector<std::pair<IrType, OrderedSet<std::string>>>{},
                          use ? use->witnessDispatchers : OrderedSet<std::string>{}, use ? use->ownership : OwnershipCleanup::Facts{},
                          use ? use->views : SpecViews::Facts{}, context && context->packages);
    if (const auto* level = defines.get("trace.level")) generator.traceLevel = *level;
    if (const auto* sink = defines.get("trace.sink")) generator.traceToStderr = *sink == "stderr";
    if (use) generator.interfaceCopiedSpecs = use->copiedSpecs();
    IrProgram generated;
    try {
        generated = generator.generate(inlined);
    } catch (const WitnessError& e) {
        out.errors = {e.message};
        return out;
    }
    if (!generator.errors.empty()) {
        out.errors = std::move(generator.errors);
        return out;
    }
    if (context) {
        context->injected = libraries.injectedDeclarations;
        context->naming = libraries.injectedIdentities;
        context->functionNames = generator.functionNames;
        context->witnessTable = generator.witnessTable();
        context->witnessDispatchers = generator.witnessDispatcherNames();
        context->ownership = generator.ownershipFacts;
    }
    // On a package interface, every function it compiled - marked in the tree
    // or generated again here - is declared, not defined.
    if (use) {
        for (const std::string& name : context->marked) {
            const std::string* canonical = generator.functionNames.get(name);
            if (!canonical) continue;
            if (!use->functions.contains(*canonical)) {
                context->mismatch = "'" + name + "' is lowered as '" + *canonical + "', which the interface does not hold";
            }
        }
        for (IrTopLevel& item : generated.items) {
            IrTopLevelFunc* func = as<IrTopLevelFunc>(item);
            if (!func) continue;
            const IrFunction& function = func->function;
            if (use->functions.contains(function.name) && !LlvmUnits::isCopied(function.name)) {
                IrTopLevelFunc copy = *func;
                copy.function.body.clear();
                copy.function.isPrecompiled = true;
                item = IrTopLevel(make(arena, std::move(copy)));
            } else if (function.isPrecompiled) {
                context->mismatch = "'" + function.name + "' was marked precompiled, but the interface does not hold it";
            }
        }
    }
    // The library members the program never reaches leave in every mode; the program's own code
    // stays as written until a release build shakes it.
    auto [exported, exportErrors] = resolveExports(generated);
    if (!exportErrors.empty()) {
        out.errors = exportErrors;
        return out;
    }
    // A package interface's compile keeps what its programs reached; a program
    // on one also keeps what the interface's code needs of it.
    OrderedSet<std::string> roots;
    for (const auto& [_, function] : exported) roots.add(function);
    if (context && context->packages) {
        for (const std::string& name : context->packages->keep) roots.add(name);
    }
    OrderedMap<std::string, IrOptimizer::Demand> demands = use ? use->demands : OrderedMap<std::string, IrOptimizer::Demand>{};
    IrOptimizer shaker(&arena, roots, demands);
    IrProgram ir = shaker.shakeLibrary(generated);
    IrProgram optimizedIr = ir;
    if (release && !watchDeclarations) {
        IrOptimizer optimizer(&arena, roots, demands);
        optimizedIr = optimizer.optimize(ir);
    }
    out.exported = exported;
    out.ast = semantic.program;
    out.libraries = front.libraries;
    out.ir = ir;
    out.optimizedIr = optimizedIr;
    out.warnings = std::move(warnings);
    return out;
}

std::pair<OrderedMap<std::string, std::string>, std::vector<std::string>> Compiler::resolveExports(const IrProgram& ir) const {
    OrderedMap<std::string, std::string> resolved;
    std::vector<std::string> errors;
    if (exports.empty()) return {resolved, errors};
    OrderedMap<std::string, const IrFunction*> functions;
    for (const IrFunction* function : ir.functions()) functions.set(function->name, function);
    auto foreign = [](const IrType& type) {
        return irIs<IrTypeInteger>(type) || irIs<IrTypeDouble>(type) || irIs<IrTypeFloat>(type) || irIs<IrTypeBool>(type) || irIs<IrTypeString>(type);
    };
    for (const std::string& name : exports) {
        std::vector<const IrFunction*> candidates;
        if (const IrFunction* const* own = functions.get(name)) {
            candidates.push_back(*own);
        } else {
            for (const auto& [_, function] : functions) {
                if (endsWith(function->name, "__" + name)) candidates.push_back(function);
            }
        }
        const IrFunction* function = candidates.size() == 1 ? candidates[0] : nullptr;
        if (name == "main") {
            errors.push_back("export 'main': a library has no entry point; export the functions a host calls");
        } else if (candidates.size() > 1) {
            std::string names;
            for (size_t i = 0; i < candidates.size(); i++) names += (i > 0 ? ", " : "") + candidates[i]->name;
            errors.push_back("export '" + name + "': more than one module declares it (" + names + ")");
        } else if (!function) {
            errors.push_back("export '" + name + "': the program declares no top-level function by that name");
        } else if (function->isTask) {
            errors.push_back("export '" + name + "': a task cannot be called through the C ABI");
        } else if (function->isFailable) {
            errors.push_back("export '" + name + "': a failable function cannot be called through the C ABI; return a status");
        } else if (!function->refParams.empty() || !function->exclusiveParams.empty() || function->variadicParam) {
            errors.push_back("export '" + name + "': parameters must be plain values");
        } else if (std::any_of(function->params.begin(), function->params.end(), [&](const IrParam& p) { return !foreign(p.second); })) {
            const IrParam& bad = *std::find_if(function->params.begin(), function->params.end(), [&](const IrParam& p) { return !foreign(p.second); });
            errors.push_back("export '" + name + "': parameter '" + bad.first + "' is not an integer, floating point, Bool or String");
        } else if (!irIs<IrTypeUnit>(function->returnType) && !foreign(function->returnType)) {
            errors.push_back("export '" + name + "': the result must be an integer, floating point, Bool, String or nothing");
        } else {
            resolved.set(name, function->name);
        }
    }
    return {resolved, errors};
}

SourceAnalysis Compiler::analyzeSource(Arena& arena, const SourceUnit& unit, bool warningsAsErrors,
                                       const OrderedMap<std::string, std::string>& defines, bool reportUnreachableLibraryWarnings,
                                       bool reportExperimental) {
    SourceAnalysis out;
    // A failure no pass located is located from its messages.
    auto failure = [&](std::vector<std::string> errors, std::vector<AzoraDiagnostic> diagnostics) {
        if (diagnostics.empty()) {
            for (const std::string& error : errors) diagnostics.push_back(LegacyDiagnosticAdapter::convert(error, unit));
        }
        out.errors = std::move(errors);
        out.diagnostics = std::move(diagnostics);
        return out;
    };
    auto warningDiagnostic = [&](const std::string& warning) {
        return LegacyDiagnosticAdapter::convert(warning, unit, DiagnosticSeverity::WARNING, DiagnosticStage::SEMANTIC);
    };

    FrontendResult front = frontend(arena, unit, false, defines);
    if (!front.program) return failure(front.errors, front.diagnostics);
    StdlibInjector& libraries = *front.libraries;
    SemanticStage stage = semantics(arena, front, defines, reportExperimental, reportUnreachableLibraryWarnings, true);
    if (!stage.semantic) return failure(stage.errors, {});
    SemanticResult& semantic = *stage.semantic;
    std::vector<AzoraDiagnostic> shorthand;
    if (!semantic.redundantVariantQualifiers.empty()) {
        // Imported and synthesized expressions can have coordinates relative to
        // a different file. Only propose the edit where the qualifier is written.
        const StringLineIndex lines(unit.text);
        for (const auto& occurrence : semantic.redundantVariantQualifiers) {
            if (occurrence.line < 1 || occurrence.column < 1) continue;
            const auto start = lines.offset(SourcePosition::of(occurrence.line - 1, occurrence.column - 1));
            const auto prefix = decodeUtf8(occurrence.qualifier + ".");
            if (!start || occurrence.length != (int32_t)prefix.size() ||
                lines.text.compare(*start, prefix.size(), prefix) != 0) continue;
            shorthand.push_back(redundantVariantQualifierDiagnostic(unit, occurrence));
        }
    }

    // Tooling keeps the successful resolutions even when a later expression has errors. The written
    // sources supply locations, not bindings; a workspace source that does not parse has no facts.
    std::vector<std::pair<SourceUnit, Program>> written = {{unit, *front.written}};
    for (const SourceUnit& source : analysisSources) {
        if (source.id == unit.id) continue;
        try {
            Parser parser(arena, Lexer(source.text).tokenize());
            written.emplace_back(source, parser.parse());
        } catch (const CompileFailure& error) {
            if (!caught(error, true)) throw;
        }
    }
    out.semanticFacts = SemanticFacts::from(*semantic.table, written, unit.id);

    std::vector<std::string> errors;
    for (const std::string& e : semantic.errors) {
        if (!startsWith(e, "warning:")) errors.push_back(e);
    }
    if (!errors.empty()) {
        std::vector<const SemanticUnresolvedSymbol*> issues = distinctIssues(semantic.unresolvedSymbols);
        std::vector<UndefinedSymbol> details;
        std::vector<AzoraDiagnostic> diagnostics;
        for (const SemanticUnresolvedSymbol* issue : issues) {
            UndefinedSymbol detail = undefinedOf(*issue, libraries, semantic.program);
            diagnostics.push_back(undefinedSymbolDiagnostic(unit, detail.symbol, issue->line, issue->column, issue->length, detail.namespace_,
                                                            detail.providerModule, detail.candidates));
            details.push_back(std::move(detail));
        }
        std::unordered_set<std::string> structured;
        for (const SemanticUnresolvedSymbol& issue : semantic.unresolvedSymbols) structured.insert(issue.renderedMessage);
        for (const std::string& message : semantic.errors) {
            if (structured.count(message)) continue;
            DiagnosticSeverity severity = startsWith(message, "warning:") ? DiagnosticSeverity::WARNING : DiagnosticSeverity::ERROR;
            diagnostics.push_back(LegacyDiagnosticAdapter::convert(message, unit, severity));
        }
        for (AzoraDiagnostic& hint : shorthand) diagnostics.push_back(std::move(hint));
        return failure(renderedErrors(semantic.errors, issues, details), std::move(diagnostics));
    }
    if (warningsAsErrors && !stage.warnings.empty()) {
        std::vector<AzoraDiagnostic> diagnostics = std::move(shorthand);
        for (const std::string& warning : stage.warnings) diagnostics.push_back(warningDiagnostic(warning));
        return failure(stage.warnings, std::move(diagnostics));
    }
    out.success = true;
    out.program = semantic.program;
    out.libraries = front.libraries;
    out.diagnostics = std::move(shorthand);
    for (const std::string& warning : stage.warnings) out.diagnostics.push_back(warningDiagnostic(warning));
    out.warnings = std::move(stage.warnings);
    return out;
}

AnalysisSnapshot Compiler::analyze(Arena& arena, const AnalysisRequest& request) {
    AnalysisSnapshot snapshot;
    for (const SourceUnit& source : request.sources) snapshot.sources.set(source.id, source);
    std::vector<std::string> roots;
    if (request.roots.empty()) {
        for (const auto& [id, _] : snapshot.sources) roots.push_back(id);
    } else {
        OrderedSet<std::string> distinct;
        for (const std::string& id : request.roots) {
            if (distinct.add(id)) roots.push_back(id);
        }
    }
    std::stable_sort(roots.begin(), roots.end(), [](const std::string& a, const std::string& b) { return compareUtf16(a, b) < 0; });

    std::vector<AzoraDiagnostic> diagnostics;
    std::vector<SemanticFacts> facts;
    bool blocked = false;
    for (const std::string& rootId : roots) {
        if (request.isCancelled()) throw AnalysisCancelled{};
        const SourceUnit* root = snapshot.sources.get(rootId);
        if (!root) continue;
        std::vector<LibrarySource> libraries = librarySources;
        for (const SourceUnit& source : request.sources) {
            if (source.id != rootId) libraries.push_back(LibrarySource{source.displayPath, source.text, false});
        }
        Compiler compiler(std::move(libraries), {}, request.sources);
        SourceAnalysis result = compiler.analyzeSource(arena, *root, request.policy.warningsAsErrors, request.defines,
                                                       request.mode != AnalysisMode::IDE, request.policy.reportExperimental);
        for (AzoraDiagnostic& diagnostic : result.diagnostics) diagnostics.push_back(std::move(diagnostic));
        facts.push_back(std::move(result.semanticFacts));
        if (result.success) {
            if (!snapshot.program) {
                snapshot.program = result.program;
                snapshot.libraries = result.libraries;
            }
        } else {
            blocked = true;
        }
        if ((int32_t)diagnostics.size() >= request.policy.maximumDiagnostics) break;
    }

    std::string versions;
    for (size_t i = 0; i < request.sources.size(); i++) {
        const SourceUnit& source = request.sources[i];
        if (i > 0) versions += "|";
        versions += source.id + ":" + str((long long)source.version.value_or(-1)) + ":" + str(stringHash(source.text));
    }
    snapshot.id = "a-" + toStringRadix((int64_t)(uint32_t)stringHash(versions), 16);
    if ((int32_t)diagnostics.size() > request.policy.maximumDiagnostics) diagnostics.resize((size_t)std::max(request.policy.maximumDiagnostics, 0));
    auto uriOf = [&](const AzoraDiagnostic& diagnostic) {
        const SourceUnit* source = snapshot.sources.get(diagnostic.primary.span.source);
        return source ? source->uri : std::string();
    };
    std::stable_sort(diagnostics.begin(), diagnostics.end(), [&](const AzoraDiagnostic& a, const AzoraDiagnostic& b) {
        int byUri = compareUtf16(uriOf(a), uriOf(b));
        if (byUri != 0) return byUri < 0;
        if (a.primary.span.start != b.primary.span.start) return a.primary.span.start < b.primary.span.start;
        return compareUtf16(a.code, b.code) < 0;
    });
    snapshot.diagnostics = std::move(diagnostics);
    if (!blocked) {
        snapshot.completeness = AnalysisCompleteness::COMPLETE;
    } else {
        bool anyProven = false;
        for (const SemanticFacts& value : facts) {
            for (const SemanticOccurrence& occurrence : value.occurrences) anyProven = anyProven || occurrence.type || occurrence.symbol;
        }
        snapshot.completeness = anyProven ? AnalysisCompleteness::PARTIAL : AnalysisCompleteness::BLOCKED;
    }
    snapshot.semanticFacts = SemanticFacts::merge(facts);
    return snapshot;
}

CompileResult Compiler::compileWithContext(Arena& arena, const std::string& source, const OrderedMap<std::string, std::string>& defines,
                                           bool release, InterfaceContext& context) {
    return compile(arena, source, release, false, defines, false, &context);
}

CompileResult Compiler::compile(Arena& arena, const std::string& source, bool release, bool debug, const OrderedMap<std::string, std::string>& defines,
                                bool reportExperimental, InterfaceContext* context) {
    CompileResult result;
    IrResult lowered = lower(arena, source, release, debug, defines, reportExperimental, context);
    if (!lowered.optimizedIr) {
        result.diagnosticSources = std::move(lowered.diagnosticSources);
        result.diagnostics = std::move(lowered.diagnostics);
        result.errors = lowered.errors;
        return result;
    }
    result.success = true;
    result.warnings = lowered.warnings;
    result.ast = lowered.ast;
    result.libraries = lowered.libraries;
    result.ir = lowered.ir;
    result.optimizedIr = lowered.optimizedIr;
    result.exported = lowered.exported;
    // The watch driver generates dispatchable code from the original IR.
    if (watchDeclarations || targets.deferCodegen) return result;
    // A feature a backend cannot yet lower degrades only its output. A package
    // build wants LLVM parts only.
    if (targets.wasm && context == nullptr) {
        try {
            result.wasm = WasmCodegen().generate(*lowered.optimizedIr);
        } catch (const CompileFailure& failure) {
            if (failure.kind != FailureKind::IllegalState) throw;
            result.backendErrors.set("wasm", failure.message);
        }
    }
    if (!targets.llvm) return result;
    const PackageInterface* use = context ? context->use : nullptr;
    auto codegen = std::make_shared<LlvmCodegen>(!exports.empty(), lowered.exported,
                                                 use ? use->typeIds : OrderedMap<std::string, int32_t>{},
                                                 use ? use->elementReads : OrderedMap<std::string, OrderedSet<int32_t>>{},
                                                 use ? use->views : SpecViews::Facts{},
                                                 use ? use->texts : TextCleanup::Facts{}, context && context->packages);
    try {
        result.llvm = codegen->generate(*lowered.optimizedIr);
    } catch (const CompileFailure& failure) {
        if (failure.kind != FailureKind::IllegalState) throw;
        result.backendErrors.set("llvm", failure.message);
    }
    if (context) {
        context->typeIds = codegen->typeIds();
        context->codegen = codegen;
    }
    return result;
}

}  // namespace azora
