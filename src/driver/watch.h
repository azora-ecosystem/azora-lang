#pragma once

#include "stdlib/stdlib_injector.h"

#include <functional>

namespace azora {

struct SourceCompilation {
    std::string source;
    std::vector<LibrarySource> libraries;
};

enum class WatchBackend { Interpreter, Llvm, Wasm, Browser };

/** The command's build settings and package resolution remain fixed while watching. */
struct WatchRun {
    std::string entry;
    std::string directory;
    std::vector<std::string> arguments;
    OrderedMap<std::string, std::string> defines;
    bool release = true;
    bool warningsAsErrors = false;
    std::function<std::vector<std::string>()> files;
    std::function<SourceCompilation()> read;

    WatchBackend backend = WatchBackend::Interpreter;
    std::vector<std::string> linkArguments;
    std::string target;

    void configure(const std::vector<std::string>& options);
    int run() const;
};

}  // namespace azora
