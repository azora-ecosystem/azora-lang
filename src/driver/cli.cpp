// The `azora` native command line: run, test and the REPL through the interpreter,
// check, compile llvm (whole, in parts, or as a foreign host's library), compile
// wasm (text, or the binary module with its JavaScript host), compile ir and ast,
// and creating, building and running projects and their dependencies.
#include "driver/cli.h"

#include "backend/llvm_codegen.h"
#include "backend/llvm_units.h"
#include "backend/wasm_assembler.h"
#include "backend/wasm_codegen.h"
#include "backend/wasm_host.h"
#include "base/chars.h"
#include "base/failure.h"
#include "base/fs.h"
#include "base/numbers.h"
#include "base/text.h"
#include "driver/analysis_protocol.h"
#include "driver/bindgen.h"
#include "driver/compiler.h"
#include "driver/toolchain.h"
#include "driver/package_interface.h"
#include "driver/project_commands.h"
#include "driver/run_commands.h"
#include "driver/source_tools.h"
#include "frontend/ast_tree.h"
#include "frontend/lexer.h"
#include "frontend/parser.h"
#include "gpu/gpu_command.h"
#include "gpu/gpu_module.h"
#include "stdlib/az_stdlib.h"

#include <algorithm>
#include <cstdio>
#include <functional>

namespace azora {

namespace {

/** A failure the command line reports as its message and exit status 1. */
[[noreturn]] void usage(const std::string& message) { fail(message); }

bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\x0B' || c == '\f' || c == '\r'; }
bool isWordChar(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }

/** True when [text] has a line that starts (after whitespace) with `import engine` as a whole word. */
bool importsEngine(const std::string& text) {
    size_t at = 0;
    while (true) {
        size_t p = at;
        while (p < text.size() && isSpace(text[p])) p++;
        if (text.compare(p, 6, "import") == 0 && p + 6 < text.size() && isSpace(text[p + 6])) {
            size_t q = p + 6;
            while (q < text.size() && isSpace(text[q])) q++;
            if (text.compare(q, 6, "engine") == 0 && (q + 6 >= text.size() || !isWordChar(text[q + 6]))) return true;
        }
        size_t next = text.find_first_of("\n\r", at);
        if (next == std::string::npos) return false;
        at = next + 1;
    }
}

std::string read(const std::string& path) {
    std::optional<std::string> text = readFile(path);
    if (!text) usage("cannot read '" + path + "'");
    return *text;
}

std::string canonical(const std::string& path) {
    std::optional<std::string> resolved = canonicalPath(path);
    if (!resolved) usage("path does not exist: '" + path + "'");
    return *resolved;
}

std::vector<std::string> sortedUtf16(std::vector<std::string> items) {
    std::sort(items.begin(), items.end(), [](const std::string& a, const std::string& b) { return compareUtf16(a, b) < 0; });
    return items;
}

/** Every `.az` file under [root], depth first, outside dot-directories; sorted. */
std::vector<std::string> walk(const std::string& root) {
    std::vector<std::string> found;
    std::function<void(const std::string&)> visit = [&](const std::string& path) {
        if (!isDirectory(path)) usage("cannot list '" + path + "'");
        std::vector<std::string> children;
        for (const std::string& name : listDirectory(path)) children.push_back(path + "/" + name);
        for (const std::string& child : sortedUtf16(children)) {
            if (isDirectory(child)) {
                if (!startsWith(substringAfterLast(child, "/"), ".")) visit(child);
            } else if (isFile(child)) {
                if (endsWith(child, ".az")) found.push_back(child);
            }
        }
    };
    visit(root);
    return sortedUtf16(found);
}

struct UnitSources {
    std::string entry;
    std::string text;
    std::vector<LibrarySource> libraries;
    /** The libraries as an analysis reads them: by file, for their declarations' locations. */
    std::vector<SourceUnit> libraryUnits;
};

/** The file at [path] and the libraries beside it: the module tree its own module names the root of. */
UnitSources sources(const std::string& path, bool engine = false) {
    UnitSources unit;
    unit.entry = canonical(path);
    unit.text = read(unit.entry);
    std::string root = substringBeforeLast(unit.entry, "/");
    std::optional<std::string> module = PackageBuild::moduleOf(unit.text);
    if (module) {
        std::vector<std::string> segments = split(*module, ".");
        int64_t index = (int64_t)segments.size() - 1;
        if (substringAfterLast(root, "/") != segments[(size_t)index] && removeSuffix(substringAfterLast(unit.entry, "/"), ".az") == segments[(size_t)index]) index--;
        while (index >= 0 && substringAfterLast(root, "/") == segments[(size_t)index]) {
            root = substringBeforeLast(root, "/");
            if (root.empty()) root = "/";
            index--;
        }
    }
    auto library = [&](const std::string& file, const std::string& relative, const std::optional<std::string>& known = std::nullopt) {
        std::string text = known ? *known : read(file);
        if (GpuModule::isGpuSource(text)) return;
        unit.libraryUnits.push_back(SourceUnit{file, file, relative, text, std::nullopt, SourceKind::WORKSPACE_LIBRARY});
        unit.libraries.push_back(LibrarySource{relative, text, true});
    };
    bool standardLibrary = module && (*module == "std" || startsWith(*module, "std."));
    if (!standardLibrary) {
        std::string prefix = (endsWith(root, "/") ? root.substr(0, root.size() - 1) : root) + "/";
        for (const std::string& file : walk(root)) {
            if (file == unit.entry || substringAfterLast(file, "/") == "main.az") continue;
            library(file, removePrefix(file, prefix));
        }
    }
    if (engine && importsEngine(unit.text)) {
        std::optional<std::string> home = envVar("AZORA_ENGINE_HOME");
        if (!home) usage("Engine project requires AZORA_ENGINE_HOME to select its matching native Engine bundle");
        std::string engineHome = canonical(*home);
        for (const std::string& file : walk(engineHome + "/packages")) {
            std::string source = read(file);
            std::optional<std::string> declared = PackageBuild::moduleOf(source);
            if (!declared) continue;
            library(file, replaceAll(*declared, ".", "/") + "/" + substringAfterLast(file, "/"), source);
        }
    }
    return unit;
}

bool has(const std::vector<std::string>& args, const std::string& flag) { return std::find(args.begin(), args.end(), flag) != args.end(); }

OrderedMap<std::string, std::string> defines(const std::vector<std::string>& args) {
    OrderedMap<std::string, std::string> out;
    traceDefines(args, out);
    if (has(args, "--debug")) {
        out.set("DEBUG", "true");
        out.set("RELEASE", "false");
    }
    if (has(args, "--release")) {
        out.set("DEBUG", "false");
        out.set("RELEASE", "true");
    }
    for (const std::string& argument : args) {
        if (startsWith(argument, "-D") && contains(argument, '=')) {
            std::string pair = argument.substr(2);
            size_t eq = pair.find('=');
            out.set(pair.substr(0, eq), pair.substr(eq + 1));
        }
    }
    return out;
}

/** `--export=a,b`: the functions a library build keeps for a foreign host. */
OrderedSet<std::string> exportsOf(const std::vector<std::string>& args) {
    OrderedSet<std::string> out;
    for (const std::string& argument : args) {
        if (!startsWith(argument, "--export=")) continue;
        for (const std::string& part : split(substringAfter(argument, "="), ",")) {
            std::string name = trim(part);
            if (!name.empty()) out.add(name);
        }
    }
    return out;
}

void printLine(const std::string& text) {
    std::fwrite(text.data(), 1, text.size(), stdout);
    std::fputc('\n', stdout);
}

void printError(const std::string& text) {
    std::fwrite(text.data(), 1, text.size(), stderr);
    std::fputc('\n', stderr);
}

/** The program compiled, or its errors on stderr and exit status 1. */
CompileResult compile(Arena& arena, const UnitSources& unit, const std::vector<std::string>& args, CompileTargets targets = {}) {
    Compiler compiler(unit.libraries, exportsOf(args));
    compiler.targets = targets;
    compiler.warningsAsErrors = has(args, "--warnings-as-errors");
    compiler.tests = false;
    CompileResult result = compiler.compile(arena, unit.text, !has(args, "--debug"), false, defines(args), has(args, "--experimental"));
    if (!result.success) {
        for (const std::string& message : result.messages(unit.entry, unit.text)) printError(message);
        std::fflush(stdout);
        std::exit(1);
    }
    return result;
}

std::string llvm(Arena& arena, const UnitSources& unit, const std::vector<std::string>& args) {
    CompileResult result = compile(arena, unit, args);
    if (const std::string* error = result.backendErrors.get("llvm")) usage("llvm target is unsupported for this program: " + *error);
    if (has(args, "--debug")) {
        LlvmCodegen codegen(!exportsOf(args).empty());
        return codegen.generate(*result.ir);
    }
    return result.llvm;
}

/** The program's WebAssembly text. */
std::string wasm(Arena& arena, const UnitSources& unit, const std::vector<std::string>& args) {
    CompileResult result = compile(arena, unit, args, CompileTargets{false, true});
    if (const std::string* error = result.backendErrors.get("wasm")) usage("wasm target is unsupported for this program: " + *error);
    return has(args, "--debug") ? WasmCodegen().generate(*result.ir) : result.wasm;
}

/**
 * The IR items [source] itself declares, by the name IR gives them. A file is
 * compiled together with the library it reaches, so most of what reaches IR was
 * written elsewhere; the file's own AST says what it declared. A source that
 * does not parse alone answers for the [compiled] program instead.
 */
OrderedSet<std::string> declaredNames(Arena& arena, const Program& compiled, const std::string& source) {
    Program own;
    try {
        Parser parser(arena, Lexer(source).tokenize());
        own = parser.parse();
    } catch (const CompileFailure&) {
        own = compiled;
    }
    OrderedSet<std::string> names;
    for (const TopLevel& item : own.items) {
        if (const auto* func = as<TopLevelFunc>(item)) names.add(func->decl.name);
        if (const auto* pack = as<TopLevelPack>(item)) names.add(pack->name);
        if (const auto* decl = as<TopLevelEnum>(item)) names.add(decl->name);
        if (const auto* decl = as<TopLevelFinDecl>(item)) names.add(decl->name);
        if (const auto* decl = as<TopLevelVarDecl>(item)) names.add(decl->name);
        if (const auto* decl = as<TopLevelLetDecl>(item)) names.add(decl->name);
        if (const auto* test = as<TopLevelTest>(item)) names.add(test->name);
        if (const auto* impl = as<TopLevelImpl>(item)) {
            for (const FuncDecl& method : impl->methods) {
                // `impl ArrayList { func any }` reaches IR as `ArrayList_any`.
                names.add(method.name);
                names.add(impl->typeName + "_" + method.name);
                names.add("__" + impl->typeName + "_" + method.name);
            }
        }
    }
    return names;
}

/** The analyzed program as a tree, or the IR it became (`--debug`: before the optimizer). */
std::string dump(Arena& arena, const UnitSources& unit, const std::vector<std::string>& args, bool ast) {
    CompileResult result = compile(arena, unit, args, CompileTargets{false, false});
    if (ast) return dumpTree(*result.ast);
    const IrProgram& ir = has(args, "--debug") ? *result.ir : *result.optimizedIr;
    return ir.prettyPrint(has(args, "--file-only") ? declaredNames(arena, *result.ast, unit.text) : OrderedSet<std::string>{});
}

/** Writes [wat] to [path]: for a `.wasm` file the binary module, with its JavaScript host beside it as `<name>.host.js`. */
void writeWasm(const std::string& path, const std::string& wat) {
    if (!endsWith(path, ".wasm")) {
        writeFile(path, wat + "\n");
        return;
    }
    std::string binary;
    try {
        binary = WasmAssembler::assemble(wat);
    } catch (const WasmAssemblyError& error) {
        usage("the WebAssembly text did not assemble: " + error.message);
    }
    writeFile(path, binary);
    writeFile(removeSuffix(path, ".wasm") + ".host.js", WasmHost::glueFor(wat) + "\n");
}

void buildProject(const std::string& directory, const std::string& action, const std::vector<std::string>& args) {
    std::string root = canonical(directory);
    std::string entry = root + "/src/main.az";
    UnitSources unit = sources(entry, true);
    std::string build = root + "/.azora-build";
    makeDirectories(build);
    std::u16string units = decodeWtf8(substringAfterLast(root, "/"));
    std::u16string kept;
    for (char16_t c : units) {
        if (isLetterOrDigit(c) || c == u'-' || c == u'_') kept.push_back(c);
    }
    std::string name = kept.empty() ? "app" : encodeUtf8(kept);
    std::string output = build + "/" + name;
    Arena arena;
    writeFile(output + ".ll", llvm(arena, unit, args));
    std::vector<std::string> link = {output + ".ll", "-Wno-override-module", "-o", output};
    bool usesEngine = std::any_of(unit.libraries.begin(), unit.libraries.end(), [](const LibrarySource& l) {
        std::optional<std::string> module = PackageBuild::moduleOf(l.source);
        return module && startsWith(*module, "engine");
    });
    if (usesEngine) {
        std::optional<std::string> home = envVar("AZORA_ENGINE_HOME");
        if (!home) usage("AZORA_ENGINE_HOME is required");
        std::string engineHome = canonical(*home);
        std::optional<std::string> runtime;
        for (const std::string& candidate : {engineHome + "/native/macos", engineHome + "/runtime/build"}) {
            if (pathExists(candidate + "/libazora_runtime.dylib")) {
                runtime = candidate;
                break;
            }
        }
        if (!runtime) usage("selected Engine bundle has no native runtime");
        for (const std::string& a : {std::string("-L"), *runtime, std::string("-lazora_runtime"), "-Wl,-rpath," + *runtime, std::string("-framework"),
                                     std::string("Cocoa"), std::string("-framework"), std::string("Metal"), std::string("-framework"),
                                     std::string("QuartzCore"), std::string("-framework"), std::string("CoreText")}) {
            link.push_back(a);
        }
    }
#ifdef _WIN32
    auto clang=findClang();
    if (!clang) usage("Set AZORA_CLANG or install clang.exe on PATH");
    link.back()=output+".exe";
    output+=".exe";
    link.push_back("-lwinpthread");
    int status=runProcess(*clang,link);
#else
    std::optional<std::string> clang = envVar("AZORA_CLANG");
    int status = runProcess(clang ? *clang : "/usr/bin/clang", link);
#endif
    if (status != 0) std::exit(status);
    printLine("built " + output);
    if (action == "play") {
        std::fflush(stdout);
        std::exit(runProcess(output, {}));
    }
}

/**
 * `compile llvm <file> --interface=<dir> --parts=N -o <out>`: the program on
 * its packages' interface kept in `<dir>` (see PackageBuild). The program's parts
 * go to `<out>`, and `<out>/link.txt` names the interface parts to link
 * (`link <path>`) and those to compile now for later builds (`prepare <path>`).
 * `--interface-sources=a,b` names the library directories that are packages;
 * `--interface-compiler=<id>` is this compiler's identity for the key.
 */
void compileOnInterface(const std::string& root, const UnitSources& unit, const std::vector<std::string>& args, int32_t parts,
                        const std::string& output) {
    std::vector<std::string> packageDirectories;
    for (const std::string& argument : args) {
        if (!startsWith(argument, "--interface-sources=")) continue;
        for (const std::string& item : split(substringAfter(argument, "="), ",")) {
            std::string directory = trim(item);
            while (!directory.empty() && directory.back() == '/') directory.pop_back();
            if (!directory.empty()) packageDirectories.push_back(directory);
        }
    }
    std::string identity = "native";
    for (const std::string& argument : args) {
        if (startsWith(argument, "--interface-compiler=")) {
            identity = substringAfter(argument, "=");
            break;
        }
    }
    makeDirectories(root);
    PackageBuild::Store store;
    store.read = [root](const std::string& path) -> std::optional<std::string> {
        std::string file = root + "/" + path;
        return isFile(file) ? readFile(file) : std::nullopt;
    };
    store.write = [root](const std::string& path, const std::string& text) {
        std::string file = root + "/" + path;
        std::string directory = substringBeforeLast(file, "/");
        makeDirectories(directory);
        std::string temporary = directory + "/." + substringAfterLast(file, "/") + "." + str(processId());
        writeFile(temporary, text);
        renamePath(temporary, file);
    };
    store.list = [root](const std::string& directory) {
        std::vector<std::string> names;
        for (const std::string& name : listDirectory(directory.empty() ? root : root + "/" + directory)) {
            if (!startsWith(name, ".")) names.push_back(name);
        }
        std::sort(names.begin(), names.end(), [](const std::string& a, const std::string& b) { return compareUtf16(a, b) < 0; });
        return names;
    };
    store.remove = [root](const std::string& path) { removeAll(root + "/" + path); };
    PackageBuild build(store, "native " + identity, [packageDirectories](const LibrarySource& library) {
        for (const std::string& directory : packageDirectories) {
            if (library.path == directory || startsWith(library.path, directory + "/")) return true;
        }
        return false;
    });
    build.warningsAsErrors = has(args, "--warnings-as-errors");
    PackageBuild::Result result = build.compile(unit.text, unit.libraries, parts, defines(args), true);
    if (!result.outcome) {
        for (const std::string& message : result.errors) printError(message);
        std::fflush(stdout);
        std::exit(1);
    }
    const PackageBuild::Outcome& outcome = *result.outcome;
    makeDirectories(output);
    for (const LlvmUnits::Part& part : outcome.parts) writeFile(output + "/" + part.name, part.text);
    std::string link;
    for (const std::string& path : outcome.link) link += "link " + root + "/" + path + "\n";
    for (const std::string& path : outcome.prepare) link += "prepare " + root + "/" + path + "\n";
    writeFile(output + "/link.txt", link);
    for (const std::string& note : outcome.notes) {
        std::string line = "azora: " + note + "\n";
        std::fwrite(line.data(), 1, line.size(), stderr);
    }
}

void compileCommand(const std::vector<std::string>& args) {
    if (args.size() < 2) usage("compile needs a target (wasm, llvm, ir, or ast) and a file");
    const std::string& target = args[1];
    bool toWasm = target == "wasm" || target == "wat";
    bool toDump = target == "ir" || target == "ast";
    bool toLlvm = target == "llvm" || target == "ll";
    if (!toWasm && !toDump && !toLlvm) failArgument("Unknown target: " + target + " (use wasm, llvm, ir, or ast)");
    // `-o <file>` writes the module there instead of to stdout.
    auto outIt = std::find(args.begin(), args.end(), "-o");
    int64_t outIndex = outIt == args.end() ? -1 : (int64_t)(outIt - args.begin());
    std::optional<std::string> outPath;
    if (outIndex >= 0) {
        if ((size_t)outIndex + 1 >= args.size()) usage("-o needs a file");
        outPath = args[(size_t)outIndex + 1];
    }
    std::optional<std::string> path;
    for (size_t i = 2; i < args.size(); i++) {
        if (!startsWith(args[i], "-") && (outIndex < 0 || (int64_t)i != outIndex + 1)) {
            path = args[i];
            break;
        }
    }
    if (!path) usage("compile requires a file");
    // `--parts=N`: the module as N parts plus the program's variables, each a file in the directory `-o` names.
    std::optional<int32_t> parts;
    for (const std::string& argument : args) {
        if (!startsWith(argument, "--parts=")) continue;
        std::optional<int32_t> n = toIntOrNull(substringAfter(argument, "="), 10);
        if (!n || *n < 1) usage("--parts needs a whole number of at least 1");
        parts = n;
        break;
    }
    for (const std::string& argument : args) {
        if (!startsWith(argument, "--interface=")) continue;
        if (!toLlvm || !parts || !outPath || has(args, "--debug") || !exportsOf(args).empty()) {
            failArgument("--interface builds the llvm target as --parts=N into the directory -o names");
        }
        std::string root = substringAfter(argument, "=");
        while (!root.empty() && root.back() == '/') root.pop_back();
        if (!startsWith(root, "/")) root = canonicalPath(".").value_or("null") + "/" + root;
        compileOnInterface(root, sources(*path), args, *parts, *outPath);
        return;
    }
    if (!toLlvm && parts) failArgument("--parts splits the llvm target into the directory -o names");
    Arena arena;
    if (toWasm) {
        std::string wat = wasm(arena, sources(*path), args);
        if (outPath) {
            writeWasm(*outPath, wat);
        } else {
            printLine(wat);
        }
        return;
    }
    std::string output = toDump ? dump(arena, sources(*path), args, target == "ast") : llvm(arena, sources(*path), args);
    if (parts) {
        if (!outPath) failArgument("--parts writes into the directory -o names");
        makeDirectories(*outPath);
        for (const LlvmUnits::Part& part : LlvmUnits::split(output, *parts)) writeFile(*outPath + "/" + part.name, part.text);
    } else if (!outPath) {
        printLine(output);
    } else {
        writeFile(*outPath, output + "\n");
    }
}

/** The value of `--name=value` among [args], or none. */
std::optional<std::string> argument(const std::vector<std::string>& args, const std::string& name) {
    for (const std::string& a : args) {
        if (startsWith(a, "--" + name + "=")) return substringAfter(a, "=");
    }
    return std::nullopt;
}

/** `--version=N`, the editor's document version: 0 when not given. */
int64_t documentVersion(const std::vector<std::string>& args) {
    std::optional<std::string> written = argument(args, "version");
    if (!written) return 0;
    std::optional<int64_t> version = toLongOrNull(*written, 10);
    if (!version) failWith(FailureKind::NumberFormat, "For input string: \"" + *written + "\"");
    return *version;
}

/**
 * Analyzes [unit] and prints the snapshot as one JSON line (protocol 1):
 * its diagnostics located in UTF-16 offsets and zero-based UTF-8 positions,
 * and, for [query], the hover, definition or completions at `--line`/`--byte`.
 */
void analyze(const UnitSources& unit, int64_t version, const std::optional<std::string>& query = std::nullopt,
             const std::vector<std::string>& args = {}) {
    SourceUnit source{unit.entry, unit.entry, unit.entry, unit.text, version, SourceKind::USER};
    AnalysisRequest request;
    request.sources.push_back(source);
    for (const SourceUnit& library : unit.libraryUnits) request.sources.push_back(library);
    request.roots = {source.id};
    request.policy.warningsAsErrors = has(args, "--warnings-as-errors");
    request.policy.reportExperimental = has(args, "--experimental");
    Arena arena;
    Compiler compiler;
    AnalysisSnapshot snapshot = compiler.analyze(arena, request);
    AnalysisProtocol protocol(snapshot);
    std::string queryFields;
    if (query) {
        std::optional<int32_t> line = argument(args, "line") ? toIntOrNull(*argument(args, "line"), 10) : std::nullopt;
        if (!line) fail(*query + " requires --line=N (zero based)");
        std::optional<int32_t> byte = argument(args, "byte") ? toIntOrNull(*argument(args, "byte"), 10) : std::nullopt;
        if (!byte) fail(*query + " requires --byte=N (zero based UTF-8)");
        if (*line < 0 || *byte < 0) failArgument("query position must be nonnegative");
        std::optional<int32_t> offset = StringLineIndex(source.text).offset(SourcePosition{*line, *byte}, PositionEncoding::UTF8);
        if (!offset) fail("query position is outside the source or splits a UTF-8 character");
        std::string value;
        if (*query == "hover") {
            value = protocol.hover(source.id, *offset);
        } else if (*query == "definition") {
            value = protocol.definition(source.id, *offset);
        } else if (*query == "complete") {
            value = protocol.complete(source.id, *offset, argument(args, "prefix").value_or(""));
        } else {
            fail("unknown semantic query '" + *query + "'");
        }
        queryFields = ",\"query\":" + AnalysisProtocol::json(*query) + ",\"result\":" + value;
    }
    printLine(protocol.line(version, queryFields));
    if (request.policy.warningsAsErrors && !snapshot.program) std::exit(ExitStatus::COMPILE_ERROR);
}

/** What `azora help` prints. */
std::string helpText() {
    return "Azora " + AzStdlib::bundleVersion() + R"(

Usage: azora <command> [options]

Commands:
  bindgen <header.h> [-o file.az] [--module name] [-I dir] [-D name=value]
                                Generate C bindings (bindgen --help for options)
  doc <path> [-o reference.md]  Generate Markdown from /** ... */ (--check for CI)
    --validate                  Check parameter, generic and return tags
  fmt <path | ->                Format a file or stdin to stdout
    --width N                   Wrap long comma-separated lists at N columns
    --check | --write           Check formatting or update a file or directory
  run <file.az> [args]          Compile and run a program
  run --watch [file.az]         Hot reload on save (also --project <dir>)
      [--llvm | --wasm]         Use native code or Node.js instead of the interpreter
      [--llvm --target=triple]   Watch a native development target
      [--wasm --browser]        Serve live WebAssembly on a private localhost URL
  test <file.az | dir>          Run `test` blocks (--strict also fails on a file
                                that does not compile; --llvm builds them
                                natively, with --link <arg> for the linker)
  test ... --check-leaks        Fail interpreted tests that leave allocated buffers live
  test ... --filter <text>      Run tests whose names contain text (case-sensitive)
  test ... --wasm               Execute a fresh WASM instance per test in Node.js
  test ... --list               List matching blocks without executing them
  test ... --release            Run optimized IR (also -O2 with --llvm)
  --trace-level <level>         Runtime traces for build, compile, run and test:
                                debug, info, warn, error, critical, todo or off
  --trace-sink <stream>         stdout (default) or stderr
  test ... --azon               Write an AZON report to stdout (files or projects)
  diagnostics                   List diagnostic codes, severities and meanings
  --warnings-as-errors          Fail check, compile, run, build, test and analyze
                                on warnings. Hints remain advisory.
  check [--experimental] <file.az>
                                Type-check without running; warnings go to
                                stderr (--experimental also reports uses of
                                @Experimental declarations). An
                                @Execution("GPU") module is checked as a shader
  compile <target> <file.az>    Output generated code (-o <file>; for wasm,
                                a .wasm file is the binary, with <name>.host.js;
                                --debug skips the optimizer;
                                --export=a,b builds a library exporting those
                                functions under their own names;
                                --parts=N -o <dir> writes llvm as N parts
                                and globals.ll, to compile one by one;
                                with --interface=<dir>
                                --interface-sources=a,b, the packages
                                in those directories are compiled once
                                into an interface kept in <dir>, and
                                link.txt beside the parts names the
                                interface's parts to link;
                                --file-only limits ir to what the file declares)
  compile <metallib|spv|dxil> <file.az>
                                Build a GPU shader (-o, --entry, --profile)
  repl                          Interactive REPL
  version                       Show version
  help                          Show this help

Projects, packages and workspaces (a directory with azora.azon,
package.azon or workspace.azon; --project <dir> names another):
  new <name>                    Create a project
  vendor [--locked]             Copy the resolved graph into vendor/
  --vendored                    Build, run or test from that snapshot only
  fetch [--update]              Resolve and cache dependencies without compiling
  --offline / --locked          For fetch, build, project run and project test:
                                use cached sources / require an unchanged lock
  build [--update] [--debug]    Resolve dependencies; link a project into build/,
                                check every source of a package; at a workspace
                                root, every member
  run [-- <args>]               Build the project and run it
  test [--llvm | --wasm]        Run the `test` blocks (every member's at a root)
  --profile <name>              Build, run or test in debug, release or a named profile
  --features <a,b>              Enable declared features in addition to the profile
  --no-default-features         Ignore manifest feature defaults
  add <name> --path <dir>       Depend on a local package
  add <name> --git <url> [--rev <commit> | --tag <tag> | --branch <branch>]
                                Depend on a package in a git repository
  remove <name>                 Drop a dependency

Editors and tools (one JSON line, protocol 1):
  analyze <file.az> [--version=N]
                                Diagnostics
  hover | definition | complete <file.az> --line=N --byte=N [--prefix=TEXT]
                                What is at a zero-based UTF-8 position
  <project> build | play | inspect
                                Build, build and run, or analyze a directory's
                                src/main.az with the selected Engine

Compile targets:
  wasm, wat       WebAssembly text (WAT)
  llvm, ll        LLVM IR text
  ir              Azora IR (pretty-printed)
  ast             AST dump (for debugging))";
}

int run(const std::vector<std::string>& args) {
    if (!args.empty() && args[0] == "bindgen") return bindgen({args.begin() + 1, args.end()});
    if (!args.empty() && args[0] == "doc") return source::docCommand({args.begin() + 1, args.end()});
    if (!args.empty() && args[0] == "fmt") return source::fmtCommand({args.begin() + 1, args.end()});
    if (!args.empty() && (args[0] == "new" || args[0] == "fetch" || args[0] == "vendor" || args[0] == "build" || args[0] == "add" || args[0] == "remove")) {
        std::vector<std::string> rest(args.begin() + 1, args.end());
        if (args[0] == "new") return ProjectCommands::create(rest);
        if (args[0] == "fetch" || args[0] == "vendor") return ProjectCommands::fetch(rest, args[0] == "vendor");
        if (args[0] == "build") return ProjectCommands::build(rest);
        return args[0] == "add" ? ProjectCommands::add(rest) : ProjectCommands::remove(rest);
    }
    if (args.size() >= 2 && (args[1] == "build" || args[1] == "play" || args[1] == "inspect")) {
#ifdef _WIN32
        // Stage exactly the same Vulkan package overlays and entry point as Studio.
        const auto project = canonical(args[0]);
        if (pathExists(project + "/azora.azon") || importsEngine(read(project + "/src/main.az"))) {
            auto python = envVar("AZORA_ENGINE_PYTHON");
            auto driver = envVar("AZORA_ENGINE_DRIVER");
            if (python && driver)
                return runProcess(*python,{"-I","-B",*driver,project,args[1]=="play"?"run":args[1]});
            auto bash = envVar("AZORA_BASH");
            auto script = envVar("AZORA_STUDIO_ENGINE_SCRIPT");
            if (!bash || !script || !isFile(*bash) || !isFile(*script))
                usage("Run Setup.cmd and use Azora.cmd to configure the Windows Engine toolchain");
            return runProcess(*bash,{*script,project,args[1]=="play"?"run":args[1]});
        }
#endif
        if (args[1] == "inspect") {
            analyze(sources(canonical(args[0]) + "/src/main.az", true), 0);
        } else {
            buildProject(args[0], args[1], std::vector<std::string>(args.begin() + 2, args.end()));
        }
        return 0;
    }
    std::string command = args.empty() ? "" : args[0];
    std::vector<std::string> rest(args.begin() + (args.empty() ? 0 : 1), args.end());
    if (command == "version" || command == "--version") {
#if defined(_WIN32)
        constexpr auto host = "Windows x64";
#elif defined(__APPLE__) && defined(__aarch64__)
        constexpr auto host = "macOS arm64";
#elif defined(__APPLE__)
        constexpr auto host = "macOS x64";
#elif defined(__aarch64__)
        constexpr auto host = "Linux arm64";
#else
        constexpr auto host = "Linux x64";
#endif
        printLine("Azora " + AzStdlib::bundleVersion() + " native " + host + "; protocol 1");
    } else if (command == "diagnostics") {
        printLine("# Azora diagnostic codes\n\nGenerated by `azora diagnostics`. Use `azora analyze file.az` for structured diagnostics.\n"
                  "`--warnings-as-errors` makes warnings fail the command while preserving their severity. Hints never fail a build.\n\n"
                  "| Code | Default severity | Meaning |\n| --- | --- | --- |");
        for (const auto& descriptor : DiagnosticRegistry::descriptors()) {
            printLine("| `" + descriptor.code + "` | " + severityName(descriptor.defaultSeverity) + " | " + descriptor.title + " |");
        }
    } else if (command == "check") {
        if (GpuCommand::handlesCheck(rest)) {
            GpuCommand::check(rest);
            printLine("No errors found.");
            return 0;
        }
        std::optional<std::string> path;
        for (const std::string& a : rest) {
            if (!startsWith(a, "-")) {
                path = a;
                break;
            }
        }
        if (!path) usage("check requires a file");
        Arena arena;
        // Warnings - a deprecated use, and with `--experimental` an experimental one - go to stderr.
        UnitSources unit = sources(*path);
        CompileResult result = compile(arena, unit, args, CompileTargets{false, false});
        for (const std::string& warning : result.messages(unit.entry, unit.text)) {
            printError(warning);
        }
        printLine("No errors found.");
    } else if (command == "compile") {
        if (GpuCommand::handlesCompile(rest)) {
            GpuCommand::compile(rest, [](const std::vector<std::string>& command) {
                return runProcess(command.front(), std::vector<std::string>(command.begin() + 1, command.end()));
            });
            return 0;
        }
        compileCommand(args);
    } else if (command == "run" || command == "test") {
        if (command == "test") return runTests(std::move(rest));
        auto split = std::find(rest.begin(), rest.end(), "--");
        if (std::find(rest.begin(), split, "--watch") == split) {
            for (auto it = rest.begin(); it != split; ++it) {
                if (*it == "--llvm" || *it == "--native" || *it == "--wasm" || *it == "--browser" ||
                    *it == "--target" || startsWith(*it, "--target=")) {
                    printError("run " + *it + " requires --watch");
                    return ExitStatus::USAGE;
                }
            }
        } else {
            bool native = false, wasm = false, target = false;
            for (auto it = rest.begin(); it != split; ++it) {
                native |= *it == "--llvm" || *it == "--native";
                wasm |= *it == "--wasm" || *it == "--browser";
                if (*it == "--target") {
                    if (it + 1 == split || startsWith(*(it + 1), "-")) usage("--target needs a triple");
                    *it += "=" + *(it + 1);
                    rest.erase(it + 1);
                    split = std::find(rest.begin(), rest.end(), "--");
                }
                if (startsWith(*it, "--target=")) {
                    if (target || *it == "--target=") usage("choose a single watch target");
                    target = true;
                }
            }
            if (native && wasm) {
                printError("choose one watch backend with --llvm or --wasm");
                return ExitStatus::USAGE;
            }
            if (target && !native) usage("a native watch target requires --llvm");
        }
        return namesProject({rest.begin(), split}) ? ProjectCommands::run(rest) : runFile(rest);
    } else if (command == "repl") {
        return repl();
    } else if (command == "analyze") {
        auto file = std::find_if(rest.begin(), rest.end(), [](const auto& arg) { return !startsWith(arg, "-"); });
        if (file == rest.end()) fail("analyze requires a file");
        UnitSources unit = sources(*file);
        analyze(unit, documentVersion(args), std::nullopt, args);
    } else if (command == "hover" || command == "definition" || command == "complete") {
        if (rest.empty()) fail(command + " requires a file");
        UnitSources unit = sources(rest[0], true);
        analyze(unit, documentVersion(args), command, args);
    } else if (command.empty() || command == "help" || command == "--help") {
        printLine(helpText());
    } else if (endsWith(command, ".az") || endsWith(command, ".azora")) {
        return runFile({command});
    } else {
        usage("unknown native compiler command '" + command + "'");
    }
    return 0;
}

}  // namespace

int runCli(const std::vector<std::string>& args) {
    try {
        std::vector<std::string> normalized;
        bool forwarded = false;
        for (size_t i = 0; i < args.size(); i++) {
            const auto& arg = args[i];
            if (arg == "--") forwarded = true;
            std::string key = substringBefore(arg, "=");
            if (forwarded || (key != "--trace-level" && key != "--trace-sink")) {
                normalized.push_back(arg);
                continue;
            }
            if (key == arg && i + 1 == args.size()) {
                printError(key + " needs a value");
                return ExitStatus::USAGE;
            }
            std::string value = lowercase(key == arg ? args[++i] : substringAfter(arg, "="));
            static const OrderedSet<std::string> levels{"debug", "info", "warn", "error", "critical", "todo", "off"};
            if (key == "--trace-level" ? !levels.contains(value) : (value != "stdout" && value != "stderr")) {
                printError("invalid " + key + " value '" + value + "'");
                return ExitStatus::USAGE;
            }
            normalized.push_back(key + "=" + value);
        }
        int status = run(normalized);
        std::fflush(stdout);
        return status;
    } catch (const CompileFailure& failure) {
        std::fflush(stdout);
        printError(failure.message);
        return 1;
    }
}

}  // namespace azora
