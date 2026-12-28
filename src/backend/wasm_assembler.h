// WebAssembly text to the binary format, so a program the WebAssembly backend
// compiles runs without an external assembler (TARGETS_DIP §4).
//
// It reads the text format as WasmCodegen writes it - a module of folded
// S-expressions - and accepts the standard spellings around it: flat
// instruction sequences, `block`/`loop`/`if` with labels and result types,
// every core numeric, memory and control instruction, the bulk-memory and
// saturating-truncation instructions (`0xFC`), and the SIMD instructions on
// whole vectors and lanes (`0xFD`). What it does not know is an error that
// names the line, never a guess.
//
// The output carries a `name` section with the function names, so a trap in a
// browser or Node names the Azora function it happened in.
#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace azora {

/** Text the assembler does not accept, as `line N: …`. */
struct WasmAssemblyError {
    std::string message;
};

namespace WasmAssembler {

/** The binary module [wat] describes, with a `name` section when [names]. Throws WasmAssemblyError. */
std::string assemble(std::string_view wat, bool names = true);

/** Export the initial instance's global cells, or import those same cells,
 * memory and table in a patch. Record the layout for compatibility checks. */
std::string assembleLive(std::string_view wat, bool patch, std::vector<std::string>& layout);

}  // namespace WasmAssembler
}  // namespace azora
