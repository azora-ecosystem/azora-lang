#include "driver/test_run.h"

#include "backend/wasm_assembler.h"
#include "backend/wasm_codegen.h"
#include "backend/wasm_host.h"
#include "base/failure.h"
#include "base/fs.h"
#include "base/process.h"
#include "base/text.h"
#include "ir/ir_optimizer.h"
#include "packages/azon.h"

#include <algorithm>
#include <set>

namespace azora {
namespace {

// One fresh instance per process isolates globals, traps and failed assertions.
// Pass the export name as data. No test name or source text becomes JavaScript.
const char* DRIVER = R"js(
const fs = require('node:fs')
const vm = require('node:vm')
const bytes = fs.readFileSync(__dirname + '/tests.wasm')
let output = ''
let instance
function run() {
  const path = process.env.AZORA_WASM_TEST_HOST
  const services = path ? require(require('node:path').resolve(path))(() => instance.exports.memory) : {}
  const host = azoraHost(chunk => { output = (output + chunk).slice(-4096) }, services, [])
  instance = new WebAssembly.Instance(new WebAssembly.Module(bytes), host.imports)
  host.attach(instance)
  const test = instance.exports[process.argv[2]]
  if (typeof test !== 'function') throw Error('missing test export')
  test()
}
try {
  vm.runInNewContext('run()', {run}, {timeout: 120000})
  process.stdout.write('AZORA_TEST_OK')
} catch (error) {
  const index = instance?.exports.__azora_test_child?.value
  if (index) {
    const children = JSON.parse(fs.readFileSync(__dirname + '/children.json', 'utf8'))
    process.stderr.write('failed child: ' + children[index] + '\n')
  }
  process.stderr.write((output ? output + '\n' : '') + String(error))
  process.exitCode = 1
}
)js";

}  // namespace

std::vector<TestResult> TestRun::runWasm(const IrProgram& program) const {
    // The production WASM backend ignores test blocks. Turn the selected
    // bodies into ordinary exported functions in a temporary IR view.
    Arena arena;
    auto all = program.tests();
    const std::string active = "__azora_test_child";
    std::vector<std::string> children{"null"};
    auto mark = [&](int64_t index) -> IrStmt {
        return make(arena, IrStmtAssignment{active, make(arena, IrExprIntLiteral{index})});
    };
    std::vector<std::string> names;
    std::vector<IrTopLevelFunc> wrappers;
    wrappers.reserve(all.size());
    IrProgram module = program;
    std::erase_if(module.items, [](const IrTopLevel& item) { return item.kind() == IrTopLevelKind::Test; });
    std::set<std::string> symbols;
    for (auto* f : module.functions()) symbols.insert(f->name);
    for (size_t i = 0; i < all.size(); i++) {
        const auto& test = *all[i];
        if (!contains(test.name, filter)) continue;
        names.push_back(test.name);
        std::string symbol = "__azora_test_" + str(i);
        while (!symbols.insert(symbol).second) symbol += "_";
        auto& wrapper = wrappers.emplace_back();
        wrapper.function.name = symbol;
        wrapper.function.returnType = IrTypes::unit();
        // A trap can come from deep inside a helper. Keep the current child
        // in an exported global that survives the trap, outside captured output.
        for (const IrStmt& stmt : test.body) {
            const auto* scope = as<IrStmtScope>(stmt);
            if (scope && scope->label) {
                wrapper.function.body.push_back(mark((int64_t)children.size()));
                children.push_back(Azon::quote(*scope->label));
            }
            wrapper.function.body.push_back(stmt);
            if (scope && scope->label) wrapper.function.body.push_back(mark(0));
        }
        module.items.emplace_back(&wrapper);
    }
    if (names.empty()) return {};
    std::vector<TestResult> results;
    auto failed = [&](const std::string& reason) {
        for (size_t i = results.size(); i < names.size(); i++) results.push_back({names[i], false, reason});
        return results;
    };
    std::string stage = "WASM lowering";
    try {
        if (children.size() > 1) {
            IrStmt slot = make(arena, IrStmtVarDecl{active, IrTypes::intType(), make(arena, IrExprIntLiteral{0})});
            module.items.emplace_back(make(arena, IrTopLevelGlobal{slot, active}));
        }
        OrderedSet<std::string> roots;
        for (const auto& wrapper : wrappers) roots.add(wrapper.function.name);
        module = IrOptimizer(&arena, std::move(roots)).unusedSymbolElimination(module);
        WasmCodegen generator;
        auto wat = generator.generate(module);
        auto binary = WasmAssembler::assemble(wat);
        stage = "WASM test setup";
        auto work = createTemporaryDirectory("azora-wasm-tests");
        if (!work) return failed("cannot create a temporary WASM test directory");
        struct Cleanup {
            std::string path;
            ~Cleanup() { removeAll(path); }
        } cleanup{*work};
        writeFile(*work + "/tests.wasm", binary);
        if (children.size() > 1) writeFile(*work + "/children.json", "[" + join(children, ",") + "]");
        auto script = *work + "/run.cjs";
        writeFile(script, "const azoraHost = " + WasmHost::glueFor(wat) + ";\n" + DRIVER);
        stage = "WASM execution (requires Node.js or AZORA_NODE)";
        auto node = envVar("AZORA_NODE").value_or("node");
        for (size_t i = 0; i < names.size(); i++) {
            auto result = captureProcess({node, script, wrappers[i].function.name}, std::nullopt, 125);
            if (result.status == 0 && endsWith(result.output, "AZORA_TEST_OK")) {
                results.push_back({names[i], true, std::nullopt});
            } else {
                auto error = trim(result.output);
                if (error.empty()) error = "Node.js did not complete the test (set AZORA_NODE to the node executable)";
                results.push_back({names[i], false, takeUnits(error, 4500)});
            }
        }
    } catch (const WasmAssemblyError& error) {
        return failed("WASM assembly failed: " + error.message);
    } catch (const CompileFailure& error) {
        if (error.kind == FailureKind::StackOverflow) throw;
        return failed(stage + " failed: " + error.message);
    }
    return results;
}

}  // namespace azora
