// See resolver.h.
#include "packages/resolver.h"

#include "base/chars.h"
#include "base/failure.h"
#include "base/fs.h"
#include "base/text.h"
#include "frontend/lexer.h"
#include "packages/package_host.h"
#include "packages/vendor.h"

#include <algorithm>

namespace azora {

namespace {

/** The first twelve characters of a commit. */
std::string shortened(const std::string& commit) { return commit.substr(0, 12); }

std::string describe(const Lockfile::Locked& locked) {
    if (locked.source != "git") return "path " + locked.path;
    return locked.url.value_or("null") + " at " + (locked.rev ? shortened(*locked.rev) : "null");
}

/** A short, stable name for [url] in the cache: FNV-1a, 64 bits. */
std::string fingerprint(const std::string& url) {
    uint64_t hash = 0xCBF29CE484222325ull;
    for (char byte : utf8BytesReplacingLoneSurrogates(url)) {
        hash ^= (unsigned char)byte;
        hash *= 0x100000001B3ull;
    }
    static const char digits[] = "0123456789abcdef";
    std::string out;
    for (int shift = 60; shift >= 0; shift -= 4) out += digits[(hash >> shift) & 0xF];
    return out;
}

std::string missingManifest(const std::string& dir) {
    return dir + " has no " + Manifest::FILE + "; create a project with 'azora new <name>'";
}

}  // namespace

std::optional<Manifest> PackageResolver::readManifest(const std::string& dir) const {
    for (const char* name : Manifest::NAMES) {
        std::string file = Paths::join(dir, name);
        if (pathExists(file)) return Manifest::parse(dir, file, PackageHost::readText(file));
    }
    return std::nullopt;
}

std::optional<Lockfile> PackageResolver::readLock(const std::string& dir) const {
    std::string path = Paths::join(dir, Lockfile::FILE);
    if (!pathExists(path)) {
        if (options.locked) throw PackageError{"--locked requires " + path + ". Run azora fetch first."};
        return std::nullopt;
    }
    auto lock = Lockfile::parse(path, PackageHost::readText(path));
    if (options.vendored) Vendor::verify(dir, lock);
    return lock;
}

PackageResolver::Resolution PackageResolver::resolve(const std::string& projectDir, bool update) {
    std::string dir = PackageHost::canonical(projectDir);
    std::optional<Manifest> manifest = readManifest(dir);
    if (!manifest) throw PackageError{missingManifest(dir)};
    auto lock = readLock(dir);
    auto result = resolveUnit(*manifest, dir, lock, update);
    if (options.locked && result.lock.render() != lock->render())
        throw PackageError{"--locked: " + dir + "/azora.lock would change. Run azora fetch to update it."};
    return result;
}

std::optional<std::string> PackageResolver::enclosingWorkspace(const std::string& dir) const {
    std::string member = PackageHost::canonical(dir);
    std::string at = Paths::parent(member);
    while (true) {
        std::optional<Manifest> manifest;
        try {
            manifest = readManifest(at);
        } catch (const PackageError&) {
        }
        if (manifest && manifest->isWorkspace()) {
            for (const std::string& listed : manifest->members) {
                if (PackageHost::canonical(Paths::join(at, listed)) == member) return at;
            }
        }
        std::string parent = Paths::parent(at);
        if (at == parent) return std::nullopt;
        at = parent;
    }
}

PackageResolver::Workspace PackageResolver::resolveWorkspace(const std::string& rootDir, bool update) {
    std::string root = PackageHost::canonical(rootDir);
    std::optional<Manifest> manifest = readManifest(root);
    if (!manifest) throw PackageError{root + " has no " + Manifest::FILE};
    if (!manifest->isWorkspace() || manifest->members.empty()) throw PackageError{manifest->file + " lists no workspace members"};
    std::optional<Lockfile> lock = readLock(root);
    Workspace workspace{*manifest, {}, {}};
    for (const std::string& member : manifest->members) {
        std::optional<Manifest> declared = readManifest(PackageHost::canonical(Paths::join(root, member)));
        if (!declared) throw PackageError{manifest->file + ": the member " + member + " has no " + Manifest::FILE};
        workspace.members.push_back(resolveUnit(*declared, root, lock, update));
    }
    for (const Resolution& resolution : workspace.members) {
        for (const Lockfile::Locked& entry : resolution.lock.packages) {
            const Lockfile::Locked* earlier = workspace.lock.find(entry.name);
            if (!earlier) {
                workspace.lock.packages.push_back(entry);
            } else if (!(*earlier == entry)) {
                throw PackageError{"workspace members resolve '" + entry.name + "' differently: " + describe(*earlier) + " and " + describe(entry)};
            }
        }
    }
    if (options.locked && workspace.lock.render() != lock->render())
        throw PackageError{"--locked: " + root + "/azora.lock would change. Run azora fetch to update it."};
    return workspace;
}

/** One unit's graph while it is followed. */
struct PackageResolver::Graph {
    /** The directory the lockfile lives in: path packages are recorded relative to it. */
    std::string root;
    const std::optional<Lockfile>& lock;
    bool update;
    OrderedMap<std::string, Resolved> resolved;
    std::vector<std::string> visiting;
};

void PackageResolver::visit(Graph& graph, const Manifest::Dependency& dependency, const Manifest& from, const Origin& origin) {
    if (std::find(graph.visiting.begin(), graph.visiting.end(), dependency.name) != graph.visiting.end()) {
        std::vector<std::string> cycle = graph.visiting;
        cycle.push_back(dependency.name);
        throw PackageError{"dependency cycle: " + join(cycle, " -> ")};
    }
    std::string dir;
    Origin packageOrigin;
    const Lockfile::Locked* vendored = nullptr;
    if (options.vendored) {
        vendored = &Vendor::match(graph.root, *graph.lock, from, dependency);
        dir = Vendor::location(graph.root, dependency.name);
    } else if (dependency.path) {
        dir = PackageHost::canonical(Paths::join(from.dir, *dependency.path));
        if (origin.git && dir != origin.root && !startsWith(dir, origin.root + "/")) {
            throw PackageError{"'" + dependency.name + "' leaves the repository " + origin.url + ": path " + *dependency.path + " from " + from.dir};
        }
        packageOrigin = origin;
    } else {
        packageOrigin = checkout(dependency, graph.lock, graph.update);
        dir = packageIn(packageOrigin.root, dependency.name, *dependency.git);
    }
    std::optional<Manifest> manifest = readManifest(dir);
    if (!manifest) throw PackageError{"dependency '" + dependency.name + "': " + dir + " has no " + Manifest::FILE};
    const Manifest::Identity* declared = manifest->unit();
    if (!declared) throw PackageError{"dependency '" + dependency.name + "': " + manifest->file + " declares no package"};
    if (declared->name != dependency.name) {
        throw PackageError{"dependency '" + dependency.name + "' is the package '" + declared->name + "' (" + manifest->file + ")"};
    }
    if (vendored) Vendor::checkSources(dir, *manifest);
    if (const Resolved* existing = graph.resolved.get(dependency.name)) {
        if (existing->dir != dir) throw PackageError{"two packages are named '" + dependency.name + "': " + existing->dir + " and " + dir};
        return;
    }
    graph.visiting.push_back(dependency.name);
    for (const Manifest::Dependency& next : manifest->dependencies) visit(graph, next, *manifest, packageOrigin);
    graph.visiting.pop_back();
    Lockfile::Locked locked{declared->name, declared->version, "path", "", {}, {}, {}};
    if (vendored) {
        locked = *vendored;
        if (locked.version != declared->version) throw PackageError{"vendored version differs for " + declared->name};
    } else if (packageOrigin.git) {
        locked.source = "git";
        locked.path = Paths::relative(packageOrigin.root, dir);
        if (locked.path == ".") locked.path = "";
        locked.url = packageOrigin.url;
        locked.reference = packageOrigin.reference;
        locked.rev = packageOrigin.rev;
    } else {
        locked.path = Paths::relative(graph.root, dir);
    }
    graph.resolved.set(dependency.name, Resolved{declared->name, declared->version, dir, Paths::join(dir, declared->src), declared->module,
                                                 manifest->native, locked});
}

PackageResolver::Resolution PackageResolver::resolveUnit(const Manifest& manifest, const std::string& lockRoot, const std::optional<Lockfile>& lock,
                                                         bool update) {
    const Manifest::Identity* unit = manifest.unit();
    if (!unit) throw PackageError{manifest.file + " declares no project or package"};
    Graph graph{lockRoot, lock, update, {}, {unit->name}};
    for (const Manifest::Dependency& dependency : manifest.dependencies) visit(graph, dependency, manifest, Origin{});
    Resolution resolution{manifest, {}, {}};
    for (const auto& [name, resolved] : graph.resolved) {
        resolution.packages.push_back(resolved);
        resolution.lock.packages.push_back(resolved.locked);
    }
    return resolution;
}

std::string PackageResolver::packageIn(const std::string& checkout, const std::string& name, const std::string& url) const {
    auto named = [&](const std::optional<Manifest>& manifest) { return manifest && manifest->unit() && manifest->unit()->name == name; };
    std::optional<Manifest> top = readManifest(checkout);
    if (named(top)) return checkout;
    if (top) {
        for (const std::string& member : top->members) {
            std::string dir = PackageHost::canonical(Paths::join(checkout, member));
            if (named(readManifest(dir))) return dir;
        }
    }
    throw PackageError{"the repository " + url + " has no package named '" + name + "'"};
}

std::string PackageResolver::cache() const {
    std::optional<std::string> chosen = envVar("AZORA_HOME");
    return chosen ? PackageHost::canonical(*chosen) : Paths::join(PackageHost::home(), ".azora");
}

/**
 * The first git that runs: `AZORA_GIT`, then `git` from `PATH`, then the
 * system's. A `PATH` can lead to a git this machine cannot execute (an
 * x86-only build on Apple silicon without Rosetta); that one is passed over.
 */
const std::string& PackageResolver::gitTool() {
    if (foundGit) return *foundGit;
    std::vector<std::string> candidates;
    if (std::optional<std::string> chosen = envVar("AZORA_GIT")) candidates.push_back(*chosen);
    candidates.push_back("git");
    candidates.push_back("/usr/bin/git");
    for (const std::string& candidate : candidates) {
        if (PackageHost::run({candidate, "--version"}).status == 0) {
            foundGit = candidate;
            return *foundGit;
        }
    }
    throw PackageError{"git dependencies need git, and none of " + join(candidates, ", ") + " runs; set AZORA_GIT to a git that does"};
}

std::string PackageResolver::git(const std::vector<std::string>& arguments, const std::string& what) {
    std::vector<std::string> command{gitTool()};
    command.insert(command.end(), arguments.begin(), arguments.end());
    ProcessOutput result = PackageHost::run(command);
    if (result.status != 0) {
        // The subcommand: past `-C <dir>`, the first word that is not an option.
        size_t at = arguments.front() == "-C" ? 2 : 0;
        while (startsWith(arguments[at], "-")) at++;
        throw PackageError{"git " + arguments[at] + " failed for " + what + ":\n" + trim(result.output)};
    }
    return trim(result.output);
}

bool PackageResolver::gitSucceeds(const std::vector<std::string>& arguments) {
    std::vector<std::string> command{gitTool()};
    command.insert(command.end(), arguments.begin(), arguments.end());
    return PackageHost::run(command).status == 0;
}

/** A checkout of [dependency]'s repository at the commit the lock or the manifest names. */
PackageResolver::Origin PackageResolver::checkout(const Manifest::Dependency& dependency, const std::optional<Lockfile>& lock, bool update) {
    const std::string& url = *dependency.git;
    const Lockfile::Locked* locked = lock ? lock->find(dependency.name) : nullptr;
    if (locked && (update || locked->source != "git" || locked->url != url || locked->reference != dependency.reference() || !locked->rev)) locked = nullptr;
    if (options.locked && !locked)
        throw PackageError{"--locked: no matching azora.lock entry for '" + dependency.name + "'. Run azora fetch to update it."};
    // One clone per repository and one checkout per commit, whichever of its
    // packages a dependency names: two packages of one repository at one
    // commit share their sibling packages rather than doubling them.
    std::string address = url;
    while (!address.empty() && address.back() == '/') address.pop_back();
    std::u16string letters;
    for (char16_t c : units(removeSuffix(substringAfterLast(address, "/"), ".git"))) {
        if (isLetterOrDigit(c) || c == u'-' || c == u'_') letters += c;
    }
    std::string id = (letters.empty() ? "repository" : encodeUtf8(letters)) + "-" + fingerprint(url);
    std::string db = Paths::join(cache(), "git/db/" + id);
    bool fresh = false;
    if (!pathExists(db)) {
        if (options.offline) throw PackageError{"--offline: '" + dependency.name + "' is not cached. Run azora fetch first."};
        progress("Fetching " + url);
        makeDirectories(Paths::parent(db));
        git({"clone", "--bare", "--quiet", url, db}, url);
        fresh = true;
    }
    auto fetch = [&] { git({"-C", db, "fetch", "--quiet", "--force", "--tags", url, "+refs/heads/*:refs/heads/*"}, url); };
    auto has = [&](const std::string& commit) { return gitSucceeds({"-C", db, "cat-file", "-e", commit + "^{commit}"}); };

    std::string rev;
    if (locked) {
        rev = *locked->rev;
        if (!has(rev)) {
            if (options.offline) throw PackageError{"--offline: missing cached commit " + rev + " for '" + dependency.name + "'"};
            fetch();
            if (!has(rev)) throw PackageError{url + " has no commit " + rev + ", which " + Lockfile::FILE + " pins for '" + dependency.name + "'"};
        }
    } else {
        if (!fresh && !options.offline) {
            progress("Updating " + url);
            fetch();
        }
        std::string wanted = "HEAD";
        if (dependency.rev) {
            wanted = *dependency.rev;
        } else if (dependency.tag) {
            wanted = "refs/tags/" + *dependency.tag;
        } else if (dependency.branch) {
            wanted = "refs/heads/" + *dependency.branch;
        }
        rev = git({"-C", db, "rev-parse", "--verify", "--quiet", wanted + "^{commit}"},
                  (options.offline ? "--offline cache for " : "") + dependency.name + " (" + dependency.reference() + ") in " + url);
    }
    std::string checkout = Paths::join(cache(), "git/checkouts/" + id + "/" + shortened(rev));
    if (!pathExists(Paths::join(checkout, ".git"))) {
        progress("Checking out " + dependency.name + " at " + shortened(rev));
        makeDirectories(Paths::parent(checkout));
        git({"clone", "--quiet", "--no-checkout", db, checkout}, url);
        git({"-C", checkout, "checkout", "--quiet", "--detach", rev}, url);
    }
    return Origin{true, url, dependency.reference(), rev, PackageHost::canonical(checkout)};
}

namespace {

/**
 * A package's sources are placed under its module path (`engine.ecs` →
 * `engine/ecs/…`), where their module declarations say they are; a project's
 * keep their place under its `src`.
 */
OrderedMap<std::string, LibrarySource> sourcesUnder(const std::string& srcDir, const std::optional<std::string>& module) {
    if (module && (*module == "std" || startsWith(*module, "std."))) {
        throw PackageError{srcDir + ": module prefix '" + *module + "' is reserved for the standard library"};
    }
    std::string prefix = module ? replaceAll(*module, ".", "/") + "/" : "";
    OrderedMap<std::string, LibrarySource> out;
    for (const std::string& file : PackageHost::azoraSources(srcDir)) {
        std::string source = PackageHost::readText(file);
        // Check the entry and even unused libraries before injection. Lexing
        // distinguishes a declaration from examples in comments and strings.
        if (contains(source, "module") && contains(source, "std")) {
            try {
                auto tokens = Lexer(source).tokenize();
                for (size_t i = 1; i < tokens.size(); i++) {
                    if (tokens[i - 1].type == TokenType::MODULE && tokens[i].lexeme == "std") {
                        throw PackageError{file + ": module 'std' and its children are reserved for the standard library"};
                    }
                }
            } catch (const CompileFailure& failure) {
                throw PackageError{file + ": " + failure.message};
            }
        }
        out.set(file, LibrarySource{prefix + Paths::relative(srcDir, file), std::move(source), true});
    }
    return out;
}

}  // namespace

std::vector<LibrarySource> BuildPlan::librariesFor(const std::string& file) const {
    std::vector<LibrarySource> libraries;
    for (const auto& [path, source] : ownSources) {
        if (path != file && path != entryPath) libraries.push_back(source);
    }
    libraries.insert(libraries.end(), dependencySources.begin(), dependencySources.end());
    return libraries;
}

BuildPlan BuildPlan::of(const PackageResolver::Resolution& resolution) {
    const Manifest& manifest = resolution.project;
    const Manifest::Identity& unit = *manifest.unit();
    std::string srcDir = PackageHost::canonical(Paths::join(manifest.dir, unit.src));
    BuildPlan plan;
    plan.name = unit.name;
    plan.projectDir = manifest.dir;
    plan.isPackage = !manifest.project;
    plan.ownSources = sourcesUnder(srcDir, plan.isPackage ? unit.module : std::nullopt);
    if (plan.isPackage) {
        if (plan.ownSources.empty()) throw PackageError{manifest.file + ": the package '" + unit.name + "' has no sources under " + unit.src};
    } else {
        plan.entryPath = PackageHost::canonical(Paths::join(srcDir, unit.entry));
        if (!plan.ownSources.contains(*plan.entryPath)) {
            throw PackageError{manifest.file + ": the entry " + unit.src + "/" + unit.entry + " does not exist"};
        }
    }
    auto link = [&](const Manifest::Native& native, const std::string& dir) {
        for (const std::string& framework : native.frameworks) plan.frameworks.add(framework);
        for (const std::string& lib : native.libs) plan.libs.add(lib);
        for (const std::string& source : native.sources) plan.cSources.add(PackageHost::canonical(Paths::join(dir, source)));
    };
    for (const PackageResolver::Resolved& package : resolution.packages) {
        for (const auto& [path, source] : sourcesUnder(PackageHost::canonical(package.srcDir), package.module)) plan.dependencySources.push_back(source);
        link(package.native, package.dir);
    }
    link(manifest.native, manifest.dir);
    return plan;
}

}  // namespace azora
