#include "packages/vendor.h"

#include "base/fs.h"
#include "base/sha256.h"
#include "base/text.h"

#include <algorithm>
#include <filesystem>
#include <map>

namespace azora::Vendor {
namespace fs = std::filesystem;
namespace {

// Keep the bundle portable. Neither symlinks nor source roots outside the package
// can be reconstructed from a standalone copy.
void relativeOnly(const std::string& name) {
    fs::path path(name);
    if (path.empty() || path.is_absolute() || contains(name, '\\') || contains(name, '\0'))
        throw PackageError{"invalid vendor path: " + name};
    for (const auto& part : path)
        if (part == "..") throw PackageError{"path outside vendored package: " + name};
}

void regular(const fs::path& path) {
    if (fs::is_symlink(fs::symlink_status(path)) || (!fs::is_directory(path) && !fs::is_regular_file(path)))
        throw PackageError{"cannot vendor symlink or special file: " + path.string()};
}

std::string digest(const fs::path& dir) {
    std::map<std::string, std::string> files;
    for (const auto& entry : fs::recursive_directory_iterator(dir)) {
        const auto& file = entry.path();
        regular(file);
        auto relative = file.lexically_relative(dir).generic_string();
        if (relative == "contents.sha256") continue;
        if (entry.is_directory()) files[relative] = "directory";
        else {
            auto bytes = readFile(file.string());
            if (!bytes) throw PackageError{"cannot read " + file.string()};
            files[relative] = Sha256::hex(*bytes);
        }
    }
    Sha256 sha;
    for (const auto& [name, hash] : files) {
        sha.update(str(name.size()) + ":" + name + hash + "\n");
    }
    return sha.hex() + "\n";
}

void copyPackage(const PackageResolver::Resolved& package, const fs::path& dest) {
    const fs::path dir = fs::path(package.dir).lexically_normal();
    auto manifest = PackageResolver([](const std::string&) {}).readManifest(package.dir);
    if (!manifest || !manifest->unit()) throw PackageError{"missing manifest in " + package.dir};
    checkSources(package.dir, *manifest);
    fs::create_directories(dest);
    auto copy = [&](const fs::path& file) {
        regular(file);
        auto relative = file.lexically_normal().lexically_relative(dir);
        relativeOnly(relative.generic_string());
        auto to = dest / relative;
        fs::create_directories(to.parent_path());
        fs::copy_file(file, to, fs::copy_options::overwrite_existing);
    };
    copy(manifest->file);
    for (const auto& entry : fs::directory_iterator(dir)) {
        auto name = entry.path().filename().string();
        if (startsWith(name, "LICENSE") || startsWith(name, "NOTICE") || startsWith(name, "COPYING")) {
            if (entry.is_regular_file()) copy(entry.path());
        }
    }
    auto src = (dir / manifest->unit()->src).lexically_normal();
    fs::create_directories(dest / manifest->unit()->src);
    if (!fs::exists(src) && package.native.sources.empty()) throw PackageError{"missing package sources in " + src.string()};
    if (fs::exists(src)) for (fs::recursive_directory_iterator it(src), end; it != end; ++it) {
        auto name = it->path().filename().string();
        if (startsWith(name, ".") || name == "build" || name == "vendor" || name == "node_modules") {
            it.disable_recursion_pending();
            continue;
        }
        regular(it->path());
        if (it->is_regular_file() && it->path().extension() == ".az") copy(it->path());
    }
    for (const auto& source : package.native.sources) {
        auto file = dir / source;
        copy(file);
        for (const auto& entry : fs::directory_iterator(file.parent_path())) {
            auto ext = entry.path().extension();
            if (ext == ".h" || ext == ".hpp" || ext == ".inc") copy(entry.path());
        }
    }
}

}  // namespace

std::string location(const std::string& root, const std::string& name) {
    relativeOnly(name);
    if (name == "." || contains(name, '/')) throw PackageError{"invalid vendor package name: " + name};
    return root + "/vendor/packages/" + name;
}

void checkSources(const std::string& dir, const Manifest& manifest) {
    auto check = [&](const std::string& name) {
        relativeOnly(name);
        fs::path path(dir);
        for (const auto& part : fs::path(name)) {
            path /= part;
            if (entryKind(path.string()) == "Symlink") throw PackageError{"cannot vendor symlink: " + path.string()};
        }
    };
    check(manifest.unit()->src);
    for (const auto& name : manifest.native.sources) check(name);
}

void verify(const std::string& root, const Lockfile& lock) {
    const std::string dir = root + "/vendor";
    try {
        if (entryKind(dir) != "Directory" || entryKind(dir + "/azora.lock") != "File" ||
            readFile(dir + "/azora.lock") != lock.render())
            throw PackageError{"missing or outdated vendor/azora.lock, run azora vendor"};
        if (entryKind(dir + "/contents.sha256") != "File" || readFile(dir + "/contents.sha256") != digest(dir))
            throw PackageError{"vendored files have changed in " + dir};
    } catch (const fs::filesystem_error& e) {
        throw PackageError{e.what()};
    }
}

const Lockfile::Locked& match(const std::string& root, const Lockfile& lock,
                              const Manifest& from, const Manifest::Dependency& dep) {
    auto entry = lock.find(dep.name);
    auto stale = [&]() { throw PackageError{"vendored dependency '" + dep.name + "' differs from azora.lock"}; };
    if (!entry) stale();
    if (dep.git) {
        if (entry->source != "git" || entry->url != dep.git || entry->reference != dep.reference() || !entry->rev) stale();
    } else {
        // Resolve paths in the original graph even after the original directories disappear.
        fs::path base = fs::path(from.dir).lexically_relative(root);
        auto parent = lock.find(from.unit()->name);
        if (parent && from.dir == location(root, parent->name)) {
            base = parent->path;
            if (entry->source != parent->source || entry->url != parent->url || entry->rev != parent->rev) stale();
        } else if (entry->source != "path") stale();
        auto expected = (base / *dep.path).lexically_normal();
        if (expected.filename().empty()) expected = expected.parent_path();
        if (expected != fs::path(entry->path).lexically_normal()) stale();
    }
    return *entry;
}

void create(const std::string& root, const Lockfile& lock, const std::vector<PackageResolver::Resolution>& members) {
    std::string dir = root + "/vendor";
    std::string stage = root + "/.azora-vendor-" + str(processId());
    try {
        if (!fs::create_directory(stage)) throw PackageError{"vendor staging directory is busy: " + stage};
        struct Cleanup {
            std::string path;
            ~Cleanup() { if (!path.empty()) removeAll(path); }
        } cleanup{stage};
        auto next = stage + "/vendor";
        makeDirectories(next + "/packages");
        std::map<std::string, std::string> copied;
        for (const auto& member : members) {
            for (const auto& package : member.packages) {
                if (copied.contains(package.name)) continue;
                auto dest = location(stage, package.name);
                if (entryKind(dest)) throw PackageError{"colliding vendor names: " + package.name};
                copyPackage(package, dest);
                copied.emplace(package.name, dest);
            }
        }
        writeFile(next + "/azora.lock", lock.render());
        writeFile(next + "/contents.sha256", digest(next));
        bool replace = entryKind(dir).has_value();
        if (replace) {
            // Never replace an unrelated directory or discard local edits.
            if (entryKind(dir) != "Directory" || entryKind(dir + "/azora.lock") != "File" ||
                entryKind(dir + "/contents.sha256") != "File" || readFile(dir + "/contents.sha256") != digest(dir))
                throw PackageError{"refusing to overwrite an unmanaged or modified vendor directory"};
            if (readFile(dir + "/contents.sha256") == readFile(next + "/contents.sha256")) return;
            renamePath(dir, stage + "/old");
        }
        try {
            renamePath(next, dir);
        } catch (...) {
            if (replace) {
                try {
                    renamePath(stage + "/old", dir);
                } catch (...) {
                    cleanup.path.clear();
                    throw PackageError{"restore previous vendor directory from " + stage + "/old"};
                }
            }
            throw;
        }
    } catch (const fs::filesystem_error& e) {
        throw PackageError{e.what()};
    }
}

}  // namespace azora::Vendor
