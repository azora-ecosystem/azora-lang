// The WebAssembly heap allocator exercised directly, with the runtime text the
// backend emits. These are the properties a program cannot observe: which
// block an allocation reuses, what it contains, and which misuse traps. Needs
// node; without it the tests pass without running, unless
// AZORA_REQUIRE_NATIVE_TESTS=1.
#include "unit.h"

#include "backend/wasm_assembler.h"
#include "backend/wasm_codegen.h"
#include "backend/wasm_host.h"
#include "base/fs.h"
#include "base/process.h"

using namespace azora;

namespace {

bool nodeRuns() {
    static const bool runs = [] {
        try {
            return captureProcess({"node", "--version"}).status == 0;
        } catch (const CompileFailure&) {
            return false;
        }
    }();
    if (!runs && envVar("AZORA_REQUIRE_NATIVE_TESTS") == std::optional<std::string>("1")) unit::failed(__FILE__, __LINE__, "node is required");
    return runs;
}

/** What a module running [body] as `main` prints, and how node ends. `%` stands for WAT's `$`. */
ProcessOutput execute(const std::string& body, const std::string& memory) {
    std::string main = "(func (export \"main\") (local $a i32) (local $b i32) (local $c i32) (local $i i32)\n" + replaceAll(body, "%", "$") + ")\n";
    std::string wat = "(module\n(import \"env\" \"print_i32\" (func $print_i32 (param i32)))\n(memory (export \"memory\") " + memory + ")\n" +
                      wasmHeapGlobals(1024) + "\n" + wasmAllocatorRuntime() +
                      // A program's own destroys what a block holds; this one says what it was asked to.
                      "\n(func $__drop_elements (param $kind i32) (param $p i32) (call $print_i32 (local.get $kind)))\n" + main + ")\n";
    std::string directory = createTemporaryDirectory("azora-wat").value();
    ProcessOutput output;
    try {
        writeFile(directory + "/program.wasm", WasmAssembler::assemble(wat));
        writeFile(directory + "/driver.js",
                  "const bytes = require('fs').readFileSync(process.argv[2]);\n"
                  "const createHost = " + WasmHost::glueFor(wat) + ";\n"
                  "const host = createHost((text) => process.stdout.write(text), {});\n"
                  "WebAssembly.instantiate(bytes, host.imports).then(({instance}) => {\n"
                  "  host.attach(instance);\n"
                  "  instance.exports.main();\n"
                  "}).catch(e => { console.log(String(e)); process.exit(1); });\n");
        output = captureProcess({"node", directory + "/driver.js", directory + "/program.wasm"}, std::nullopt, 60);
    } catch (const WasmAssemblyError& error) {
        unit::failed(__FILE__, __LINE__, error.message);
    }
    removeAll(directory);
    return output;
}

void expectPrints(int line, const std::string& expected, const std::string& body) {
    if (!nodeRuns()) return;
    ProcessOutput output = execute(body, "1");
    unit::expectEqual(__FILE__, line, 0, output.status);
    unit::expectEqual(__FILE__, line, expected, trim(output.output));
}

/** [body] prints [expected] and then stops with the `unreachable` trap. */
void expectTraps(int line, const std::string& expected, const std::string& body, const std::string& memory = "1") {
    if (!nodeRuns()) return;
    ProcessOutput output = execute(body, memory);
    unit::expectEqual(__FILE__, line, 1, output.status);
    unit::expectEqual(__FILE__, line, trim(expected + "\nRuntimeError: unreachable"), trim(output.output));
}

#define PRINTS(expected, body) expectPrints(__LINE__, expected, body)
#define TRAPS(...) expectTraps(__LINE__, __VA_ARGS__)

}  // namespace

TEST(aFreedBlockIsReusedOnlyWithinItsSizeClass) {
    PRINTS("1\n1\n1", R"(
        (local.set %a (call %__alloc (i32.const 24)))
        (call %__free (local.get %a))
        (local.set %b (call %__alloc (i32.const 100)))
        (call %print_i32 (i32.ne (local.get %b) (local.get %a)))
        (local.set %b (call %__alloc (i32.const 20)))
        (call %print_i32 (i32.eq (local.get %b) (local.get %a)))
        (local.set %c (call %__alloc (i32.const 20)))
        (call %print_i32 (i32.ne (local.get %c) (local.get %a))))");
}

TEST(freedBlocksAreReusedMostRecentFirst) {
    PRINTS("1\n1", R"(
        (local.set %a (call %__alloc (i32.const 8)))
        (local.set %b (call %__alloc (i32.const 8)))
        (call %__free (local.get %a))
        (call %__free (local.get %b))
        (call %print_i32 (i32.eq (call %__alloc (i32.const 8)) (local.get %b)))
        (call %print_i32 (i32.eq (call %__alloc (i32.const 8)) (local.get %a))))");
}

TEST(liveBlocksAreAlignedAndDisjoint) {
    // Sizes 0 through 64 in turn: each block is 8-aligned and starts after the
    // previous payload, including the zero-size ones.
    PRINTS("0", R"(
        (local.set %b (i32.const 0))
        (block %done (loop %next
          (local.set %a (call %__alloc (local.get %i)))
          (if (i32.and (local.get %a) (i32.const 7)) (then (call %print_i32 (i32.const -1))))
          (if (i32.le_u (local.get %a) (local.get %b)) (then (call %print_i32 (i32.const -2))))
          (local.set %b (i32.add (local.get %a) (local.get %i)))
          (local.set %i (i32.add (local.get %i) (i32.const 1)))
          (br_if %next (i32.le_u (local.get %i) (i32.const 64)))))
        (call %print_i32 (i32.const 0)))");
}

TEST(aReusedBlockIsZeroed) {
    PRINTS("1\n0\n0", R"(
        (local.set %a (call %__alloc (i32.const 16)))
        (i64.store (local.get %a) (i64.const -1))
        (i64.store offset=8 (local.get %a) (i64.const -1))
        (call %__free (local.get %a))
        (local.set %b (call %__alloc_buffer (i32.const 4) (i32.const 4)))
        (call %print_i32 (i32.eq (local.get %b) (local.get %a)))
        (call %print_i32 (i32.wrap_i64 (i64.load (local.get %b))))
        (call %print_i32 (i32.wrap_i64 (i64.load offset=8 (local.get %b)))))");
}

TEST(allocationGrowsMemory) {
    PRINTS("1\n1\n77", R"(
        (call %print_i32 (i32.eq (memory.size) (i32.const 1)))
        (local.set %a (call %__alloc (i32.const 200000)))
        (call %print_i32 (i32.ge_u (memory.size) (i32.const 4)))
        (i32.store8 (i32.add (local.get %a) (i32.const 199999)) (i32.const 77))
        (call %print_i32 (i32.load8_u (i32.add (local.get %a) (i32.const 199999)))))");
}

TEST(freeingNullDoesNothing) {
    PRINTS("1", R"(
        (call %__free (i32.const 0))
        (call %print_i32 (i32.const 1)))");
}

TEST(freeingAConstantDoesNothing) {
    // The program's own texts lie below the heap.
    PRINTS("1", R"(
        (call %__free (i32.const 16))
        (call %print_i32 (i32.const 1)))");
}

TEST(aTextGoesWithItsLastOwner) {
    // Two owners more, each counted above the size class.
    const std::string kept = R"(
        (local.set %a (call %__alloc (i32.const 8)))
        (i32.store (local.get %a) (i32.const 77))
        (i32.store (i32.sub (local.get %a) (i32.const 8)) (i32.add (i32.load (i32.sub (local.get %a) (i32.const 8))) (i32.const 512)))
        (call %__free (local.get %a))
        (call %__free (local.get %a))
        (call %print_i32 (i32.load (local.get %a)))
        (call %__free (local.get %a))
        (call %print_i32 (i32.eq (call %__alloc (i32.const 8)) (local.get %a))))";
    PRINTS("77\n1", kept);
    TRAPS("77\n1", kept + "(call %__free (local.get %a)) (call %__free (local.get %a))");
}

TEST(aBlockIsAskedToDestroyWhatItHolds) {
    PRINTS("5\n1\n0", R"(
        (local.set %a (call %__alloc_buffer (i32.const 4) (i32.const 8)))
        (call %__holds (local.get %a) (i32.const 5))
        (call %__free (local.get %a))
        (local.set %b (call %__alloc_buffer (i32.const 4) (i32.const 8)))
        (call %print_i32 (i32.eq (local.get %b) (local.get %a)))
        (call %__free (local.get %b))
        (call %print_i32 (i32.const 0)))");
}

TEST(aSecondPurgeTraps) {
    TRAPS("1", R"(
        (local.set %a (call %__alloc (i32.const 8)))
        (call %__free (local.get %a))
        (call %print_i32 (i32.const 1))
        (call %__free (local.get %a)))");
}

TEST(anInteriorPointerTraps) {
    for (const char* offset : {"8", "4"}) {
        TRAPS("", std::string("(local.set %a (call %__alloc (i32.const 32)))\n(call %__free (i32.add (local.get %a) (i32.const ") + offset + ")))");
    }
}

TEST(memoryTheAllocatorNeverHandedOutTraps) {
    TRAPS("", "(call %__free (i32.const 1032))");
    TRAPS("", R"(
        (local.set %a (call %__alloc (i32.const 8)))
        (call %__free (i32.add (local.get %a) (i32.const 64))))");
}

TEST(anOversizedOrNegativeRequestTraps) {
    TRAPS("", "(drop (call %__alloc (i32.const " + std::to_string(WASM_MAX_ALLOC + 1) + ")))");
    TRAPS("", "(drop (call %__alloc (i32.const -1)))");
    TRAPS("", "(drop (call %__alloc_buffer (i32.const " + std::to_string(WASM_MAX_ALLOC / 4 + 1) + ") (i32.const 4)))");
    TRAPS("", "(drop (call %__alloc_buffer (i32.const -1) (i32.const 8)))");
}

TEST(exhaustingMemoryTraps) {
    TRAPS("1", R"(
        (drop (call %__alloc (i32.const 60000)))
        (call %print_i32 (i32.const 1))
        (drop (call %__alloc (i32.const 60000))))",
          "1 2");
}
