// The code of a program's packages, compiled once and kept, with what a
// program built on them needs to know of it.
//
// A game's packages (the Engine's) are most of what it compiles, and they do
// not change while the game is edited. The interface holds their functions as
// LLVM parts (`parts`) and, for each, what the program around it must agree
// on: its signature (`functions`), what its code needs the program to define
// (`demands`, `imports`), the numbers its code was compiled with (spec type
// ids, witness descriptors), and the names the packages' declarations had.
//
// A program built on the interface is still given every declaration: its own
// code is checked and compiled against them as before. A precompiled
// function's body is neither analysed nor generated again
// (`FuncDecl.precompiled`); the program declares it, and the interface's
// object is linked in its place.
//
// What depends on the program as a whole stays the program's to compile: a
// function that enumerates `reflect<*>`, a specialization over a program's
// type, the dispatch functions over every type's descriptor or spec
// implementation, and every variable with its initializer. The interface's
// parts call those by name.
//
// Nothing here relies on it being right by luck. Where the program disagrees
// with the interface - a name, a signature, a type's layout, a spec's
// implementations - PackageBuild compiles the whole program as before.
#pragma once

#include "backend/llvm_codegen.h"
#include "backend/llvm_units.h"
#include "base/ordered.h"
#include "frontend/ast.h"
#include "ir/ir_optimizer.h"
#include "ir/ir_type.h"
#include "ir/ownership_cleanup.h"
#include "ir/text_cleanup.h"
#include "stdlib/stdlib_injector.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace azora {

struct PackageInterface {
    /** A type that implements a spec, and the function each of the spec's methods calls for it. */
    struct SpecImpl {
        std::string spec;
        std::string type;
        OrderedMap<std::string, std::string> methods;
    };

    static constexpr const char* FORMAT = "azora-package-interface";
    static constexpr int32_t VERSION = 10;

    std::string key;
    /** The packages' declarations compiled, as `module::name`. */
    OrderedSet<std::string> roots;
    /** The functions (canonical IR names) the packages' compile kept: those programs reached. */
    OrderedSet<std::string> keep;
    /** Each precompiled function's canonical name → its declaration (`declare …`). */
    OrderedMap<std::string, std::string> functions;
    /** Each precompiled function's name as lowered from the tree → its canonical name. */
    OrderedMap<std::string, std::string> lowered;
    /** What each precompiled function's code needs of the program (see IrOptimizer::Demand). */
    OrderedMap<std::string, IrOptimizer::Demand> demands;
    /** Each precompiled function's array parameters whose elements it reads. */
    OrderedMap<std::string, OrderedSet<int32_t>> elementReads;
    /**
     * The spec parameters each precompiled function only looks at (see
     * SpecViews) and, as its code assumed them, those of the program's
     * functions it calls.
     */
    OrderedMap<std::string, OrderedSet<int32_t>> lookedAt;
    /** What each precompiled function does with text and, as its code assumed them, the program's functions it calls. */
    TextCleanup::Facts texts;
    /** The spec type ids its code stores in dynamic values. */
    OrderedMap<std::string, int32_t> typeIds;
    /** The spec implementations its code may hand to dynamic dispatch. */
    std::vector<SpecImpl> specImpls;
    /** The witness descriptors its code passes, in descriptor order, with what each is used for. */
    std::vector<std::pair<IrType, OrderedSet<std::string>>> witnesses;
    /** The witness dispatch functions (as lowered) its code calls. */
    OrderedSet<std::string> witnessDispatchers;
    /** `module::name` → the name that declaration had in the packages' compile. */
    OrderedMap<std::string, std::string> naming;
    /** What its parts declare that the program must define → that declaration. */
    OrderedMap<std::string, std::string> imports;
    /** The named types its parts define → their definitions. */
    OrderedMap<std::string, std::string> types;
    /** Variables only its code uses that no initializer sets (reactive storage, the error slot) → their definitions. */
    OrderedMap<std::string, std::string> supplies;
    /** Its parts' file names, beside the interface. */
    std::vector<std::string> parts;
    /** What each precompiled function keeps, hands back and allocates. */
    OwnershipCleanup::Facts ownership;
    /** The same, as its code assumed them, of the program's functions it calls. */
    OwnershipCleanup::Facts expectations;

    /** The interface as the text kept beside its parts. */
    /** The specs whose values its code copies. */
    OrderedSet<std::string> copiedSpecs() const;
    std::string render() const;
    /** The interface [text] records, or none when it is not one (another version, or cut short). */
    static std::optional<PackageInterface> parse(Arena& arena, const std::string& text);

    /**
     * [program] with the functions [lowered] names marked precompiled
     * (members by the name memberSymbol lowers them under), and the names it
     * marked.
     */
    static std::pair<Program, OrderedSet<std::string>> mark(Arena& arena, const Program& program, const OrderedSet<std::string>& lowered);
};

/**
 * What one compile takes from, and reports to, a PackageBuild: compiling the
 * packages themselves (`packages`), or a program on their interface (`use`),
 * or - with neither - the whole program, reporting what it reached.
 */
struct InterfaceContext {
    /**
     * Compiling the packages for a program: in the program's naming (its own
     * module, its imports of the packages, the names it declares, the
     * symbols its foreign bridges link to), without the program's own code,
     * injecting [roots] and keeping [keep].
     */
    struct Packages {
        OrderedSet<std::string> programModules;
        OrderedSet<std::string> shadowed;
        OrderedSet<std::string> foreignSymbols;
        std::vector<std::pair<std::string, std::string>> roots;
        OrderedSet<std::string> keep;
    };

    std::optional<Packages> packages;
    const PackageInterface* use = nullptr;

    /** Library declarations injected, as `module::name`. */
    OrderedSet<std::string> injected;
    /** `module::name` → the name each injected declaration took. */
    OrderedMap<std::string, std::string> naming;
    /** The functions (as lowered) whose code enumerates the program; see ReflectDecoExpander::enumerating. */
    OrderedSet<std::string> enumerating;
    /** Each function's name as lowered → its canonical IR name. */
    OrderedMap<std::string, std::string> functionNames;
    std::vector<std::pair<IrType, OrderedSet<std::string>>> witnessTable;
    OrderedSet<std::string> witnessDispatchers;
    OwnershipCleanup::Facts ownership;
    OrderedMap<std::string, int32_t> typeIds;
    /** The code generator of the compile, which answers what a function does with its array and spec parameters. */
    std::shared_ptr<LlvmCodegen> codegen;
    /** What `use` marked precompiled in the tree (as lowered). */
    OrderedSet<std::string> marked;
    /** Why the program cannot be built on `use`, found while compiling it. */
    std::optional<std::string> mismatch;

    /** Which array parameters' elements the function [name] reads, as the compile's code generator found. */
    std::optional<OrderedSet<int32_t>> elementReads(const std::string& name) const;
    /** Which spec parameters the function [name] only looks at, as the compile's code generator found. */
    std::optional<OrderedSet<int32_t>> lookedAt(const std::string& name) const;
    /** What the compile's functions do with text, as its code generator found. */
    TextCleanup::Facts texts() const;
};

/**
 * Builds a program on its packages' interface, keeping the interface in a
 * store under a key made of everything its code follows from: the packages'
 * sources, the standard library, the compiler (its identity), the defines,
 * and the program's naming of the packages (its module, its imports of them,
 * the names it declares, the symbols its foreign bridges link to).
 *
 * - With an interface for that key, the program is compiled on it; the result
 *   is checked against the interface and, where they disagree, the whole
 *   program is compiled instead.
 * - Without one, the whole program is compiled, and the interface is made
 *   from what it reached, for the builds after it.
 * - When the program comes to use a package declaration the interface lacks,
 *   it compiles that declaration itself, and the interface is made again with
 *   it.
 */
struct PackageBuild {
    /** Files under the interface cache's root, by relative path. */
    struct Store {
        std::function<std::optional<std::string>(const std::string& path)> read;
        /** Writes the text at the path whole: a reader never sees part of it. */
        std::function<void(const std::string& path, const std::string& text)> write;
        /** The entries directly in a directory (names, not paths); empty when there is none. */
        std::function<std::vector<std::string>(const std::string& directory)> list;
        /** Removes a file, or a directory with everything in it. */
        std::function<void(const std::string& path)> remove;
    };

    /**
     * A build's outcome: the program's [parts], the interface parts to link
     * with them ([link]) and those to compile now for later builds
     * ([prepare]), as paths under the store's root, and what happened
     * ([notes]).
     */
    struct Outcome {
        std::vector<LlvmUnits::Part> parts;
        std::vector<std::string> link;
        std::vector<std::string> prepare;
        std::vector<std::string> notes;
    };

    /** The outcome, or the errors of a program that does not compile. */
    struct Result {
        std::optional<Outcome> outcome;
        std::vector<std::string> errors;
    };

    static constexpr const char* INTERFACE = "interface.txt";
    static constexpr const char* FAILED = "failed.txt";

    PackageBuild(Store store, std::string compilerIdentity, std::function<bool(const LibrarySource&)> isPackageSource)
        : store(std::move(store)), compilerIdentity(std::move(compilerIdentity)), isPackageSource(std::move(isPackageSource)) {}

    Result compile(const std::string& entry, const std::vector<LibrarySource>& libraries, int32_t parts,
                   const OrderedMap<std::string, std::string>& defines, bool release);

    /** The module a source declares, from its header. */
    static std::optional<std::string> moduleOf(const std::string& source);

private:
    Store store;
    std::string compilerIdentity;
    /** Which library sources are packages (the rest are the program's own modules). */
    std::function<bool(const LibrarySource&)> isPackageSource;
};

/** An IrType as text and back, for what a package interface records of types. */
namespace IrTypeCodec {
std::string encode(const IrType& type);
/** The type [text] encodes; fails with IllegalState when it is not one. */
IrType decode(Arena& arena, const std::string& text);
}  // namespace IrTypeCodec

}  // namespace azora
