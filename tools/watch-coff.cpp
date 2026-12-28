// Generate a pair of real compiler outputs for the Windows CI runners.
// The CI link and execution stages run natively on each Windows architecture.
#include "backend/llvm_codegen.h"
#include "backend/hot_reload.h"
#include "base/failure.h"
#include "base/fs.h"
#include "base/text.h"
#include "driver/compiler.h"
#include "driver/native_watch.h"
#include "driver/toolchain.h"

#include <cstdio>

using namespace azora;

int main(int argc, char** argv) {
    if (argc != 5) return 2;
    try {
        WatchRun run;
        run.target = argv[1];
        NativeWatch target(run);
        if (!target.windows()) fail("expected a Windows target");
        std::string directory = argv[4];
        Arena arena;
        CompileResult original;
        std::vector<std::string> tokens, layout;
        for (bool patch : {false, true}) {
            Compiler compiler;
            compiler.targets = {true, false};
            compiler.tests = false;
            std::vector<std::string> next;
            compiler.watchDeclarations = &next;
            auto result = compiler.compile(arena, readFile(argv[patch ? 3 : 2]).value_or(""));
            if (!result.success || !result.ir) fail("test source did not compile");
            if (patch) {
                if (auto reason = HotReload::check(*original.ir, *result.ir, tokens == next)) fail(*reason);
            }
            LlvmCodegen codegen;
            codegen.targetTriple = run.target;
            OrderedSet<std::string> names;
            for (auto* f : result.ir->functions()) names.add(f->name);
            auto module = LlvmUnits::liveModule(codegen.generate(*result.ir), names, patch, target.windows());
            if (!patch) {
                tokens = next;
                layout = module.layout;
                original = std::move(result);
                writeFile(directory + "/link.flags", join(NativeWatch::windowsLinkFlags(), "\n"));
                writeFile(directory + "/host.c", target.hostText(module.takesArguments));
                writeFile(directory + "/base.ll", withRenamedMain(module.text));
            } else {
                if (layout != module.layout) fail("COFF layout changed");
                writeFile(directory + "/patch.ll", module.text);
            }
        }
    } catch (const CompileFailure& error) {
        std::fprintf(stderr, "%s\n", error.message.c_str());
        return 1;
    }
}
