// A package manifest, `azora.azon` (PACKAGES_DIP §2).
//
//     project: { name: "my-game" version: "0.1.0" entry: "main.az" src: "src" }
//     dependencies: {
//         azora-engine: { git: "https://example.org/azora-engine.git" tag: "v0.1.0" }
//         my-lib: { path: "../my-lib" }
//     }
//
// A directory holds a project (`project:`, something that is built and run), a
// package (`package:`, something depended on; `module:` names the module prefix
// its sources declare), or a workspace (`workspace:` with `members:`, the
// directories of its packages). `native:` lists what a package links: system
// `frameworks` and `libs`, and C `sources` compiled into the program.
// `package.azon` and `workspace.azon` (the Engine's names) are read as
// `azora.azon` is; see NAMES.
#pragma once

#include "base/ordered.h"
#include "packages/azon.h"

#include <optional>
#include <string>
#include <vector>

namespace azora {

/** A manifest, lockfile or dependency the package manager cannot use, said in a sentence. */
struct PackageError {
    std::string message;
};

struct Manifest {
    /** A project or package: what it is called and where its sources are. */
    struct Identity {
        std::string name;
        std::string version;
        std::optional<std::string> module;
        std::string entry;
        std::string src;
    };

    /** A dependency as written: a local `path`, or a `git` repository at a `rev`, `tag` or `branch`. */
    struct Dependency {
        std::string name;
        std::optional<std::string> path;
        std::optional<std::string> git;
        std::optional<std::string> rev;
        std::optional<std::string> tag;
        std::optional<std::string> branch;

        /** What the manifest asks git for, as the lockfile records it. */
        std::string reference() const;
        std::string render() const;
        /** How many of `rev`, `tag` and `branch` are given. */
        int references() const { return (int)rev.has_value() + (int)tag.has_value() + (int)branch.has_value(); }
    };

    struct Native {
        std::vector<std::string> frameworks;
        std::vector<std::string> libs;
        std::vector<std::string> sources;
    };

    struct Profile {
        bool release = false;
        std::vector<std::string> features;
    };

    OrderedMap<std::string, bool> features;
    OrderedMap<std::string, Profile> profiles;
    std::string dir;
    std::string file;
    std::string source;
    AzonValue document;
    std::optional<Identity> project;
    std::optional<Identity> pkg;
    std::vector<Dependency> dependencies;
    Native native;
    std::vector<std::string> members;

    /** The project or package this manifest declares, or null. */
    const Identity* unit() const { return project ? &*project : (pkg ? &*pkg : nullptr); }
    bool isWorkspace() const { return document.get("workspace") != nullptr || !members.empty(); }

    /** This manifest's text with [dependency] added, or replacing one of the same name. */
    std::string withDependency(const Dependency& dependency) const;
    /** This manifest's text without the dependency named [name]; unchanged when there is none. */
    std::string withoutDependency(const std::string& name) const;

    /** The manifest a project or package is created with and edited in. */
    static constexpr const char* FILE = "azora.azon";
    /** Every name a manifest may have, in the order a directory's manifest is chosen when it has more than one. */
    static constexpr const char* NAMES[] = {"package.azon", "workspace.azon", FILE};

    /** Reads [source]. Throws PackageError. */
    static Manifest parse(const std::string& dir, const std::string& file, const std::string& source);
};

}  // namespace azora
