#include "driver/test_run.h"

#include "base/text.h"
#include "driver/run_commands.h"
#include "driver/toolchain.h"
#include "packages/azon.h"

#include <algorithm>
#include <cstdio>

namespace azora {

std::optional<std::string> TestRun::parse(std::vector<std::string>& args) {
    std::vector<std::string> rest;
    for (size_t i = 0; i < args.size(); i++) {
        const std::string& arg = args[i];
        if (arg == "--filter" || startsWith(arg, "--filter=")) {
            if (!filter.empty()) return "use --filter only once";
            if (arg == "--filter") {
                if (i + 1 == args.size() || startsWith(args[i + 1], "--")) return "--filter requires a test name";
                filter = args[++i];
            } else {
                filter = arg.substr(9);
            }
            if (filter.empty()) return "--filter requires a test name";
        } else if (arg == "--azon") {
            azon = true;
        } else {
            rest.push_back(arg);
            if ((arg == "--link" || arg == "--project") && i + 1 < args.size()) rest.push_back(args[++i]);
        }
    }
    args = std::move(rest);
    return std::nullopt;
}

NativeTests TestRun::selectNative(const IrProgram& ir, const std::string& llvm) const {
    // Match symbols to the full declaration order before removing any tests.
    auto all = ir.tests();
    auto symbols = testSymbols(llvm);
    NativeTests selected;
    for (size_t i = 0; i < all.size(); i++) {
        if (!contains(all[i]->name, filter)) continue;
        selected.names.push_back(all[i]->name);
        if (symbols.size() == all.size()) selected.symbols.push_back(std::move(symbols[i]));
    }
    return selected;
}

std::vector<TestResult> TestRun::interpret(IrProgram& ir) const {
    if (!filter.empty()) {
        std::erase_if(ir.items, [&](const IrTopLevel& item) {
            const auto* test = as<IrTopLevelTest>(item);
            return test && !contains(test->name, filter);
        });
        if (ir.tests().empty()) return {};
    }
    return interpretTests(ir);
}

void TestRun::fileError(const std::string& file, const std::string& reason, const std::vector<std::string>& errors) {
    broken++;
    if (azon) {
        fileErrors += "  { file: " + Azon::quote(file) + " reason: " + Azon::quote(reason) + " diagnostics: [";
        for (const auto& error : errors) fileErrors += " " + Azon::quote(error);
        fileErrors += " ] }\n";
    } else {
        std::printf("✗ %s - %s\n", file.c_str(), reason.c_str());
        for (const auto& error : errors) std::printf("    %s\n", error.c_str());
    }
}

void TestRun::record(const std::string& file, const TestResult& result) {
    if (result.passed) passed++;
    else failed++;
    if (azon) {
        tests += "  { file: " + Azon::quote(file) + " name: " + Azon::quote(result.name) +
                 " passed: " + (result.passed ? "true" : "false") +
                 " message: " + (result.message ? Azon::quote(*result.message) : "null") + " }\n";
    } else {
        std::printf("%s %s :: %s\n", result.passed ? "✓" : "✗", file.c_str(), result.name.c_str());
        if (!result.passed && result.message) std::printf("    %s\n", result.message->c_str());
    }
}

std::string TestRun::report() const {
    if (azon) {
        return "version: 1\npassed: " + str(passed) + "\nfailed: " + str(failed) + "\nfilesFailed: " + str(broken) +
               "\ntests: [\n" + tests + "]\nfileErrors: [\n" + fileErrors + "]\n";
    }
    std::string summary = "\n" + str(passed) + " passed, " + str(failed) + " failed";
    if (broken > 0) summary += ", " + str(broken) + " file(s) failed to compile";
    return summary + "\n";
}

int TestRun::finish(bool strict) const {
    std::string text = report();
    std::fwrite(text.data(), 1, text.size(), stdout);
    std::fflush(stdout);
    if (!filter.empty() && passed + failed == 0) {
        if (broken == 0) std::fprintf(stderr, "No tests matched --filter %s\n", filter.c_str());
        return 1;
    }
    return failed > 0 || (strict && broken > 0) ? 1 : 0;
}

}  // namespace azora
