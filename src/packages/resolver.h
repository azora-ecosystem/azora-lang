// Resolving a project's dependency graph (PACKAGES_DIP §3), and what compiling a
// resolved project takes.
//
// Each dependency names a package: a `path` relative to the manifest that
// declares it, or a package in a `git` repository - the repository's root
// package, or the workspace member of that name (the Engine is a workspace).
// Dependencies are followed transitively; a name stands for one package in the
// whole graph, and a second package of the same name is an error, as is a
// cycle. A path dependency of a git package must stay inside its repository.
//
// Git repositories are cloned once into the cache (`$AZORA_HOME`, by default
// `~/.azora`) and checked out per commit. The lockfile's commit is used while
// the manifest still asks for the same thing; otherwise, and with `update`, the
// manifest's `rev`, `tag` or `branch` (or the default branch) is resolved anew.
#pragma once

#include "base/ordered.h"
#include "packages/lockfile.h"
#include "packages/manifest.h"
#include "stdlib/stdlib_injector.h"

#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace azora {

struct ResolutionOptions {
    bool offline = false;
    bool locked = false;
    bool vendored = false;
};

/** Every function that reads a manifest, a lockfile or a repository throws PackageError when it cannot. */
struct PackageResolver {
    /** A package the graph resolved to: where it is, and how the lockfile records it. */
    struct Resolved {
        std::string name;
        std::string version;
        std::string dir;
        std::string srcDir;
        std::optional<std::string> module;
        Manifest::Native native;
        Lockfile::Locked locked;
    };

    /** A project or package and the packages it depends on, transitively, in dependency order. */
    struct Resolution {
        Manifest project;
        std::vector<Resolved> packages;
        Lockfile lock;
    };

    /** A workspace (PACKAGES_DIP §2.3): its members, each resolved, and the one lockfile at its root that covers them all. */
    struct Workspace {
        Manifest root;
        std::vector<Resolution> members;
        Lockfile lock;
    };

    /** [progress] is told what takes time: fetching a repository, checking one out. */
    explicit PackageResolver(std::function<void(const std::string&)> progress, ResolutionOptions options = {})
        : progress(std::move(progress)), options(options) {
        if (options.vendored) this->options.locked = this->options.offline = true;
    }

    /** The manifest in [dir], under any of the names it may have; none when there is none. */
    std::optional<Manifest> readManifest(const std::string& dir) const;

    /**
     * Resolves the project or package in [projectDir] on its own, against the
     * lockfile beside it. A workspace member resolves through resolveWorkspace
     * instead, so that it shares the workspace's lockfile.
     */
    Resolution resolve(const std::string& projectDir, bool update);

    /** The root of the workspace that lists [dir] as a member, searching the directories above it; none when no workspace does. */
    std::optional<std::string> enclosingWorkspace(const std::string& dir) const;

    /**
     * Resolves every member of the workspace at [rootDir] against the one
     * lockfile at its root. Members may depend on each other by path; a
     * package the members share must resolve to the same source for all of them.
     */
    Workspace resolveWorkspace(const std::string& rootDir, bool update);

private:
    /** Where a package came from: the project's own tree, or a repository's checkout at [root]. */
    struct Origin {
        bool git = false;
        std::string url;
        std::string reference;
        std::string rev;
        std::string root;
    };

    struct Graph;

    std::optional<Lockfile> readLock(const std::string& dir) const;
    Resolution resolveUnit(const Manifest& manifest, const std::string& lockRoot, const std::optional<Lockfile>& lock, bool update);
    void visit(Graph& graph, const Manifest::Dependency& dependency, const Manifest& from, const Origin& origin);
    std::string packageIn(const std::string& checkout, const std::string& name, const std::string& url) const;
    std::string cache() const;
    const std::string& gitTool();
    std::string git(const std::vector<std::string>& arguments, const std::string& what);
    bool gitSucceeds(const std::vector<std::string>& arguments);
    Origin checkout(const Manifest::Dependency& dependency, const std::optional<Lockfile>& lock, bool update);

    std::function<void(const std::string&)> progress;
    ResolutionOptions options;
    std::optional<std::string> foundGit;
};

/**
 * What compiling a resolved project or package takes: its own sources, the
 * sources of every package it depends on as library modules, and what the
 * program links (PACKAGES_DIP §5).
 *
 * A project compiles from its `entry` file. A package has no entry: each of
 * its sources is compiled in turn as the entry, with the others as library
 * modules, because the compiler checks a library module only as far as the
 * entry uses it.
 */
struct BuildPlan {
    std::string name;
    std::string projectDir;
    bool isPackage = false;
    bool release = true;
    bool warningsAsErrors = false;
    OrderedMap<std::string, std::string> defines;
    /** The project's entry file; none for a package. */
    std::optional<std::string> entryPath;
    /** The project's or package's own sources: absolute path to the library module it is. */
    OrderedMap<std::string, LibrarySource> ownSources;
    std::vector<LibrarySource> dependencySources;
    OrderedSet<std::string> frameworks;
    OrderedSet<std::string> libs;
    OrderedSet<std::string> cSources;

    /** The libraries [file] (one of ownSources) compiles with as the entry: the other own sources, then the packages'. */
    std::vector<LibrarySource> librariesFor(const std::string& file) const;

    /** Throws PackageError when the project has no entry or the package no sources. */
    static BuildPlan of(const PackageResolver::Resolution& resolution);
};

}  // namespace azora
