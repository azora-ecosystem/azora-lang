// The JavaScript host a WebAssembly module of this compiler runs in: the
// `env` imports it declares, as one expression
// `(function azoraHost(write, provided) { … })`.
//
// `write(text)` receives everything the program prints. The printing imports
// are implemented by the host itself; any other import - a `bridge` the
// program declares for its host - is taken from `provided` by name, and one the
// host does not provide throws, naming it, when the program first calls it.
//
// A module whose `main` takes `...args` makes the host
// `(function azoraHost(write, provided, args) { … })`: `args` is an array of
// strings, the arguments after the program's name, and the module's exported
// `main` reads them through the host before it calls the program's.
#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace azora {
namespace WasmHost {

/** The `env` imports [wat] declares, in order and each once, as the names the module links by. */
std::vector<std::string> importsOf(std::string_view wat);

/** Whether the standard host provides this import without an embedding. */
bool provides(std::string_view name);

/** The host for a module that declares [imports]. */
std::string glue(const std::vector<std::string>& imports);

/** [wat]'s host. */
std::string glueFor(std::string_view wat);

}  // namespace WasmHost
}  // namespace azora
