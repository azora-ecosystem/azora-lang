#include "driver/case_runner.h"

#include "backend/llvm_codegen.h"
#include "backend/wasm_assembler.h"
#include "backend/wasm_codegen.h"
#include "backend/wasm_host.h"
#include "base/dump.h"
#include "base/failure.h"
#include "base/fs.h"
#include "base/sha256.h"
#include "base/text.h"
#include "diagnostics/legacy_diagnostic_adapter.h"
#include "driver/compiler.h"
#include "driver/run_text.h"
#include "frontend/ast_tree.h"
#include "frontend/ast_validator.h"
#include "frontend/lexer.h"
#include "frontend/parser.h"
#include "ir/ir_generator.h"
#include "ir/ir_optimizer.h"
#include "semantic/semantic_pipeline.h"
#include "stdlib/az_stdlib.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <thread>

#ifdef _WIN32
#include "base/process.h"
#include <windows.h>
#else
#include <sys/mman.h>
#include <sys/wait.h>
#endif
#include <unistd.h>

namespace azora {

namespace {

// -- The text form of a result ---------------------------------------------------------

std::string quoted(const std::string& text) {
    Dumper d;
    d.quoted(text);
    return std::move(d.out);
}

const char* stageName(DiagnosticStage stage) {
    static const char* const names[] = {"CONFIGURATION", "MODULE_LOADING", "LEXER",     "PARSER",    "MACRO_EXPANSION", "AST_VALIDATION",
                                        "SYMBOLS",       "TYPES",          "SEMANTIC",  "EFFECTS",   "OWNERSHIP",       "BORROWING",
                                        "CTCE",          "IR",             "BACKEND",   "COMPILER"};
    return names[(size_t)stage];
}

const char* severityText(DiagnosticSeverity severity) {
    static const char* const names[] = {"ERROR", "WARNING", "INFORMATION", "HINT"};
    return names[(size_t)severity];
}

const char* tagName(DiagnosticTag tag) {
    static const char* const names[] = {"UNNECESSARY", "DEPRECATED", "UNSAFE", "EXPERIMENTAL", "GENERATED"};
    return names[(size_t)tag];
}

const char* fixKindName(FixKind kind) {
    static const char* const names[] = {"QUICK_FIX", "REFACTOR_REWRITE", "SOURCE_FIX_ALL"};
    return names[(size_t)kind];
}

const char* applicabilityName(FixApplicability applicability) {
    static const char* const names[] = {"MACHINE_APPLICABLE", "MAYBE_INCORRECT", "HAS_PLACEHOLDERS", "UNSPECIFIED"};
    return names[(size_t)applicability];
}

const char* namespaceName(SymbolNamespace value) {
    static const char* const names[] = {"VALUE", "TYPE", "FUNCTION", "MODULE", "MEMBER", "SPEC_OR_DECORATOR"};
    return names[(size_t)value];
}

std::string at(const SourceSpan& span) { return span.source + ":" + str(span.start) + "-" + str(span.endExclusive); }

/** Everything a diagnostic carries, a line for each part it has. */
std::string diagnosticText(const AzoraDiagnostic& d) {
    std::string out = d.code + " " + severityText(d.severity) + " " + stageName(d.stage) + " " + at(d.primary.span);
    if (d.primary.label) out += " " + quoted(*d.primary.label);
    out += "\n" + DiagnosticRenderer::summary(d);
    if (const UndefinedSymbol* symbol = std::get_if<UndefinedSymbol>(&d.detail)) {
        out += "\nsymbol " + symbol->symbol + " " + namespaceName(symbol->namespace_) + " provider " + symbol->providerModule.value_or("-");
        for (const SymbolCandidate& candidate : symbol->candidates) {
            out += "\ncandidate " + candidate.name + " " + (candidate.declaration ? at(*candidate.declaration) : "-");
        }
    } else if (const RedundantVariantQualifier* redundant = std::get_if<RedundantVariantQualifier>(&d.detail)) {
        out += "\nqualifier " + redundant->qualifier + " variant " + redundant->variant;
    }
    for (const RelatedLocation& related : d.related) out += "\nrelated " + at(related.span) + " " + related.message;
    for (const DiagnosticNote& note : d.notes) out += "\nnote " + note.message;
    for (const DiagnosticSuggestion& suggestion : d.suggestions) out += "\nsuggestion " + suggestion.message;
    for (const DiagnosticFix& fix : d.fixes) {
        out += "\nfix " + fix.id + " " + fixKindName(fix.kind) + " " + applicabilityName(fix.applicability) + (fix.preferred ? " preferred" : "") +
               " " + fix.resolver.value_or("-") + " " + fix.title;
        for (const SourceEdit& edit : fix.edits) {
            out += "\nedit " + edit.source + " " + at(edit.range) + " " + quoted(edit.replacement) + " expects " +
                   (edit.expectedText ? quoted(*edit.expectedText) : "-") + " version " + (edit.requiredVersion ? str((long long)*edit.requiredVersion) : "-");
        }
    }
    if (!d.tags.empty()) {
        out += "\ntags";
        for (DiagnosticTag tag : d.tags) out += std::string(" ") + tagName(tag);
    }
    if (d.suppression) out += "\nsuppression " + *d.suppression;
    return out;
}

/** `name:` and each item on a line of its own, its further lines indented; nothing when there are none. */
std::string section(const std::string& name, const std::vector<std::string>& items) {
    if (items.empty()) return "";
    std::string out = name + ":\n";
    for (const std::string& item : items) out += "- " + replaceAll(item, "\n", "\n  ") + "\n";
    return out;
}

std::string diagnosticSection(const std::vector<AzoraDiagnostic>& diagnostics) {
    std::vector<std::string> items;
    for (const AzoraDiagnostic& diagnostic : diagnostics) items.push_back(diagnosticText(diagnostic));
    return section("diagnostics", items);
}

std::string wasmDigests(const std::string& wat) {
    std::string binary;
    try {
        static const char digits[] = "0123456789abcdef";
        std::string hex;
        for (unsigned char b : WasmAssembler::assemble(wat)) {
            hex += digits[b >> 4];
            hex += digits[b & 0xF];
        }
        binary = Sha256::hex(hex);
    } catch (const WasmAssemblyError& error) {
        binary = "the WebAssembly text did not assemble: " + error.message;
    }
    return "digest wasm-host " + Sha256::hex(WasmHost::glueFor(wat)) + "\ndigest wasm-binary " + binary + "\n";
}

/** The text [generate] answers, or the error line of a backend that cannot lower the program. */
template <typename Generate>
std::string backendText(Generate generate) {
    try {
        return generate();
    } catch (const CompileFailure& failure) {
        if (failure.kind != FailureKind::IllegalState) throw;
        return "error: " + failure.message + "\n";
    }
}

/**
 * The digest of [program]'s whole dump. An inferred member's site is a number
 * unique in the process, so the dump's sites are counted from one.
 */
std::string treeDigest(const Program& program) {
    Dumper d;
    dumpValue(d, program, 0);
    std::map<std::string, size_t> sites;
    std::string text;
    for (size_t start = 0; start <= d.out.size();) {
        size_t end = std::min(d.out.find('\n', start), d.out.size());
        std::string_view line(d.out.data() + start, end - start);
        size_t name = std::min(line.find_first_not_of(' '), line.size());
        if (startsWith(line.substr(name), "site ") && line.find_first_not_of("0123456789", name + 5) == std::string_view::npos) {
            auto found = sites.emplace(std::string(line.substr(name)), sites.size() + 1).first;
            text += std::string(line.substr(0, name)) + "site " + str((long long)found->second);
        } else {
            text += line;
        }
        if (end < d.out.size()) text += '\n';
        start = end + 1;
    }
    return Sha256::hex(text);
}

// -- One case --------------------------------------------------------------------------

struct Case {
    explicit Case(std::string directory) : directory(std::move(directory)) {
        if (std::optional<std::string> text = readFile(this->directory + "/options.txt")) {
            for (const std::string& line : split(*text, "\n")) {
                if (!line.empty()) options.push_back(split(line, "\t"));
            }
        }
    }

    std::string directory;
    /** Each line of options.txt: a name, then its values. */
    std::vector<std::vector<std::string>> options;
    /** Output file -> its text. */
    std::map<std::string, std::string> outputs;

    std::string option(const std::string& name, const std::string& otherwise) const {
        for (const std::vector<std::string>& option : options) {
            if (option[0] == name && option.size() > 1) return option[1];
        }
        return otherwise;
    }
    bool flag(const std::string& name, bool otherwise = false) const { return option(name, otherwise ? "true" : "false") == "true"; }

    std::string input(const std::string& name) const {
        std::optional<std::string> text = readFile(directory + "/" + name);
        if (!text) fail("cannot read " + directory + "/" + name);
        return *text;
    }

    OrderedMap<std::string, std::string> defines() const {
        OrderedMap<std::string, std::string> out;
        for (const std::vector<std::string>& option : options) {
            if (option[0] == "define") out.set(option.at(1), option.size() > 2 ? option[2] : "");
        }
        return out;
    }

    std::vector<LibrarySource> libraries() const {
        std::vector<LibrarySource> out;
        for (const std::vector<std::string>& option : options) {
            if (option[0] != "library" && option[0] != "library-unchecked") continue;
            std::string file = "libraries/" + str((long long)out.size() + 1) + ".az";
            out.push_back(LibrarySource{option.at(1), input(file), option[0] == "library"});
        }
        return out;
    }

    void run() {
        std::string kind = option("kind", "compile");
        if (kind == "compile") return compile();
        if (kind == "parse") return parse();
        if (kind == "analyze") return analyze();
        fail(directory + ": unknown kind '" + kind + "'");
    }

    void compile() {
        OrderedSet<std::string> exports;
        for (const std::vector<std::string>& option : options) {
            if (option[0] == "export") exports.add(option.at(1));
        }
        Compiler compiler(libraries(), exports);
        compiler.targets = {true, true};
        compiler.warningsAsErrors = flag("warnings-as-errors");
        bool release = flag("release", true);
        bool reportExperimental = flag("report-experimental");
        std::string source = input("input.az");
        OrderedMap<std::string, std::string> defined = defines();
        Arena arena;
        CompileResult result = compiler.compile(arena, source, release, flag("debug"), defined, reportExperimental);

        // What tooling would be told of the same compilation.
        std::vector<AzoraDiagnostic> diagnostics;
        {
            SourceUnit unit = Compiler::memoryUnit(source);
            SourceAnalysis analysis = compiler.analyzeSource(arena, unit, compiler.warningsAsErrors, defined, true, reportExperimental);
            if (analysis.success == result.success && analysis.errors == result.errors) {
                diagnostics = std::move(analysis.diagnostics);
            } else {
                for (const std::string& error : result.errors) diagnostics.push_back(LegacyDiagnosticAdapter::convert(error, unit));
            }
        }
        if (!result.success) {
            outputs["result.txt"] = "failure\n" + section("errors", result.errors) + diagnosticSection(diagnostics);
            return;
        }
        std::string derived = "digest ast " + treeDigest(*result.ast) + "\n";
        outputs["ir.txt"] = result.ir->prettyPrint() + "\n";
        if (release) outputs["optimized-ir.txt"] = result.optimizedIr->prettyPrint() + "\n";
        if (!result.backendErrors.contains("llvm")) outputs["llvm.ll"] = result.llvm;
        if (!result.backendErrors.contains("wasm")) {
            outputs["wasm.wat"] = result.wasm;
            derived += wasmDigests(result.wasm);
        }
        std::string text = "success\n" + section("warnings", result.warnings) + diagnosticSection(diagnostics);
        for (const auto& [target, why] : result.backendErrors) text += section(target + " error", {why});
        outputs["result.txt"] = text + derived;
        afterwards(*result.ir, *result.optimizedIr, release);
    }

    /** What ran on the case's programs: backends on the IR as lowered, and the interpreter. */
    void afterwards(const IrProgram& ir, const IrProgram& optimized, bool distinct) {
        std::string runs;
        for (const std::vector<std::string>& option : options) {
            if (option[0] == "ir-backend" && distinct) {
                if (option.at(1) == "llvm") {
                    outputs["ir-llvm.ll"] = backendText([&] { return LlvmCodegen().generate(ir); });
                } else {
                    outputs["ir-wasm.wat"] = backendText([&] { return WasmCodegen().generate(ir); });
                }
            }
            if (option[0] != "run") continue;
            std::vector<std::string> arguments(option.begin() + 2, option.end());
            runs += "====== " + join(std::vector<std::string>(option.begin() + 1, option.end()), " ") + "\n" +
                    interpretRun(option.at(1) == "ir" ? ir : optimized, arguments) + "\n";
        }
        if (!runs.empty()) outputs["run.txt"] = runs;
    }

    /** The source alone: its tree, what the validator says of it and, when asked, its analysis and IR. */
    void parse() {
        std::string source = input("input.az");
        Arena arena;
        std::optional<Program> program;
        try {
            Parser parser(arena, Lexer(source).tokenize());
            program = parser.parse();
        } catch (const CompileFailure& failure) {
            outputs["ast.txt"] = failureText(failure) + "\n";
            return;
        }
        outputs["ast.txt"] = dumpTree(*program) + "\n";
        OrderedMap<std::string, LibraryDecorator> noLibraries;
        std::string result = "digest ast " + treeDigest(*program) + "\n";
        try {
            result += section("validator", AstValidator(&noLibraries).validate(*program));
        } catch (const CompileFailure& failure) {
            result += section("validator", {failureText(failure)});
        }
        if (flag("analyze")) {
            // As a compilation starts: without the type aliases of the one before.
            IrTypes::aliases().clear();
            SemanticResult semantic = SemanticPipeline::analyze(arena, *program, {}, SemanticPipeline::Stop::All);
            result += "digest analyzed " + treeDigest(semantic.program) + "\n" + section("semantic", semantic.errors);
            outputs["analyzed.txt"] = dumpTree(semantic.program) + "\n";
            bool failed = std::any_of(semantic.errors.begin(), semantic.errors.end(), [](const std::string& e) { return !startsWith(e, "warning:"); });
            if (!failed) {
                try {
                    IrProgram ir = IrGenerator(arena, *semantic.table).generate(semantic.program);
                    IrProgram optimized = IrOptimizer(&arena).optimize(ir);
                    outputs["ir.txt"] = ir.prettyPrint() + "\n";
                    outputs["optimized-ir.txt"] = optimized.prettyPrint() + "\n";
                    outputs["ir-llvm.ll"] = backendText([&] { return LlvmCodegen().generate(ir); });
                    afterwards(ir, optimized, true);
                } catch (const CompileFailure& failure) {
                    result += section("ir", {failureText(failure)});
                }
            }
        }
        outputs["result.txt"] = result;
    }

    void analyze() {
        AnalysisRequest request;
        for (const std::vector<std::string>& option : options) {
            if (option[0] == "source") {
                static const std::map<std::string, SourceKind> kinds = {{"USER", SourceKind::USER},
                                                                        {"WORKSPACE_LIBRARY", SourceKind::WORKSPACE_LIBRARY},
                                                                        {"STANDARD_LIBRARY", SourceKind::STANDARD_LIBRARY},
                                                                        {"GENERATED", SourceKind::GENERATED},
                                                                        {"VIRTUAL", SourceKind::VIRTUAL}};
                std::string text = input("sources/" + str((long long)request.sources.size() + 1) + ".az");
                std::optional<int64_t> version;
                if (option.at(4) != "-") version = std::strtoll(option[4].c_str(), nullptr, 10);
                request.sources.push_back(SourceUnit{option.at(1), option.at(2), option.at(3), text, version, kinds.at(option.at(5))});
            } else if (option[0] == "root") {
                request.roots.push_back(option.at(1));
            }
        }
        if (option("mode", "IDE") == "BUILD") request.mode = AnalysisMode::BUILD;
        request.defines = defines();
        request.policy.warningsAsErrors = flag("warnings-as-errors");
        request.policy.reportExperimental = flag("report-experimental");
        request.policy.maximumDiagnostics = std::atoi(option("maximum-diagnostics", "200").c_str());
        Arena arena;
        AnalysisSnapshot snapshot = Compiler(libraries()).analyze(arena, request);
        outputs["result.txt"] = diagnosticSection(snapshot.diagnostics) + "program " + (snapshot.program ? "true" : "false") + "\n";
        std::string text = AnalysisText::protocol(snapshot);
        for (const SourceUnit& source : request.sources) text += "=== " + source.id + "\n" + AnalysisText::queries(snapshot, source);
        outputs["analysis.txt"] = text + "=== facts\n" + AnalysisText::facts(snapshot);
    }
};

// -- Comparing and running them all ----------------------------------------------------

/** The first line where [expected] and [actual] part, with both texts of it when [show]. */
std::string difference(const std::string& expected, const std::string& actual, bool show) {
    std::vector<std::string> a = split(expected, "\n"), b = split(actual, "\n");
    size_t line = 0;
    while (line < a.size() && line < b.size() && a[line] == b[line]) line++;
    std::string out = "line " + str((long long)line + 1);
    if (show) {
        out += "\n    expected " + (line < a.size() ? a[line] : std::string("(end)"));
        out += "\n    actual   " + (line < b.size() ? b[line] : std::string("(end)"));
    }
    return out;
}

/** [text] with its lines in order, for a run whose tasks write as they are scheduled. */
std::string sortedLines(const std::string& text) {
    std::vector<std::string> lines = split(text, "\n");
    std::sort(lines.begin(), lines.end());
    return join(lines, "\n");
}

/** Runs the case in [directory]: nothing when every output is the expected one, else what differs. */
std::string runCase(const std::string& directory, bool update, bool show) {
    Case one(directory);
    try {
        one.run();
    } catch (const CompileFailure& failure) {
        one.outputs = {{"result.txt", failureText(failure) + "\n"}};
    }
    std::string expected = directory + "/expected";
    std::string report;
    std::vector<std::string> recorded = listDirectory(expected);
    std::sort(recorded.begin(), recorded.end());
    for (const std::string& name : recorded) {
        if (one.outputs.count(name)) continue;
        if (update) {
            removeAll(expected + "/" + name);
        } else {
            report += "  " + name + ": no longer made\n";
        }
    }
    for (const auto& [name, text] : one.outputs) {
        std::optional<std::string> before = readFile(expected + "/" + name);
        if (before == text) continue;
        if (before && name == "run.txt" && one.option("run-order", "") == "any" && sortedLines(*before) == sortedLines(text)) continue;
        if (update) {
            writeFile(expected + "/" + name, text);
        } else {
            report += "  " + name + ": " + (before ? difference(*before, text, show) : "not recorded") + "\n";
        }
    }
    return report;
}

/** Every case below [path]: a directory holding input.az or sources/. */
void collectCases(const std::string& path, std::vector<std::string>& out) {
    if (isFile(path + "/input.az") || isDirectory(path + "/sources")) {
        out.push_back(path);
        return;
    }
    std::vector<std::string> names = listDirectory(path);
    std::sort(names.begin(), names.end());
    for (const std::string& name : names) {
        if (isDirectory(path + "/" + name)) collectCases(path + "/" + name, out);
    }
}

}  // namespace

int runCases(const std::vector<std::string>& args) {
    bool update = false;
    bool show = false;
    bool together = false;
    size_t jobs = std::max(1u, std::thread::hardware_concurrency());
    std::vector<std::string> cases;
    for (const std::string& arg : args) {
        if (arg == "--update") {
            update = true;
        } else if (arg == "--show") {
            show = true;
        } else if (arg == "--together") {
            together = true;
        } else if (startsWith(arg, "--jobs=")) {
            jobs = (size_t)std::max(1, std::atoi(arg.c_str() + 7));
        } else {
            size_t before = cases.size();
            collectCases(arg, cases);
            if (cases.size() == before) {
                std::fprintf(stderr, "azora __case: no cases in '%s'\n", arg.c_str());
                return 2;
            }
        }
    }
    if (cases.empty()) {
        std::fprintf(stderr, "usage: azora __case [--update] [--show] [--together] [--jobs=N] <case or directory of cases>...\n");
        return 2;
    }

#ifdef _WIN32
    size_t failed=0;
    for(const auto& directory:cases) {
        if(together) {
            auto report=runCase(directory,update,show);
            if(!report.empty()) {++failed; std::printf("DIFF %s\n%s",directory.c_str(),report.c_str());}
        } else {
            char exe[32768];
            if(!GetModuleFileNameA(nullptr,exe,sizeof exe)) fail("cannot locate case runner");
            std::vector<std::string> command={exe,"__case","--together"};
            if(update) command.push_back("--update");
            if(show) command.push_back("--show");
            command.push_back(directory);
            auto result=captureProcess(command,std::nullopt,120);
            if(result.status || result.timedOut) {++failed; std::printf("%s\n",result.output.c_str());}
        }
    }
#else
    // Each case runs in a process of its own, started with the standard library
    // parsed: none sees another's state, and one that crashes fails alone.
    // Together, each of the [jobs] processes compiles its share one after the
    // other, so that state one compilation leaves behind shows in the next.
    std::vector<std::vector<std::string>> shares(together ? std::min(jobs, cases.size()) : cases.size());
    for (size_t i = 0; i < cases.size(); i++) shares[i % shares.size()].push_back(cases[i]);
    /** How far a process is, kept where its parent can read it after a crash. */
    struct Progress {
        size_t finished;
        size_t failed;
    };
    void* shared = ::mmap(nullptr, shares.size() * sizeof(Progress), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    if (shared == MAP_FAILED) fail("cannot share memory with the cases' processes");
    Progress* progress = static_cast<Progress*>(shared);

    AzStdlib::loadPrograms();
    std::fflush(nullptr);
    std::map<pid_t, size_t> running;
    size_t failed = 0;
    size_t next = 0;
    while (next < shares.size() || !running.empty()) {
        if (next < shares.size() && running.size() < jobs) {
            size_t share = next++;
            pid_t child = ::fork();
            if (child < 0) fail("cannot start a process");
            if (child == 0) {
                for (const std::string& directory : shares[share]) {
                    std::string report = runCase(directory, update, show);
                    if (!report.empty()) {
                        report = "DIFF " + directory + "\n" + report;
                        progress[share].failed++;
                    }
                    std::fwrite(report.data(), 1, report.size(), stdout);
                    std::fflush(stdout);
                    progress[share].finished++;
                }
                ::_exit(0);
            }
            running.emplace(child, share);
            continue;
        }
        int status = 0;
        pid_t done = ::waitpid(-1, &status, 0);
        if (done < 0) {
            if (errno == EINTR) continue;
            fail("cannot wait for the cases' processes");
        }
        auto ended = running.find(done);
        if (ended == running.end()) continue;
        const std::vector<std::string>& share = shares[ended->second];
        const Progress& reached = progress[ended->second];
        failed += reached.failed;
        if (reached.finished < share.size()) {
            std::string how = WIFSIGNALED(status) ? "signal " + std::to_string(WTERMSIG(status)) : "status " + std::to_string(WEXITSTATUS(status));
            std::printf("CRASH %s (%s)\n", share[reached.finished].c_str(), how.c_str());
            size_t left = share.size() - reached.finished;
            if (left > 1) std::printf("  and %zu cases after it were not run\n", left - 1);
            failed += left;
        }
        running.erase(ended);
    }
    ::munmap(shared, shares.size() * sizeof(Progress));
#endif
    std::printf("%zu cases, %zu %s\n", cases.size(), failed, update ? "failed" : "different");
    return failed == 0 ? 0 : 1;
}

}  // namespace azora
