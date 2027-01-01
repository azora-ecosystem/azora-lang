// See package_host.h.
#include "packages/package_host.h"

#include "base/chars.h"
#include "base/failure.h"
#include "base/fs.h"
#include "base/text.h"

#ifndef _WIN32
#include <pwd.h>
#endif
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <functional>

namespace azora {

std::string PackageHost::readText(const std::string& path) {
    errno = 0;
    std::optional<std::string> bytes = readFile(path);
    if (!bytes) {
        int reason = errno;
        fail(path + " (" + (reason != 0 ? std::strerror(reason) : "cannot be read") + ")");
    }
    return encodeUtf8(decodeUtf8(*bytes));
}

std::vector<std::string> PackageHost::azoraSources(const std::string& dir) {
    std::vector<std::string> found;
    std::function<void(const std::string&)> visit = [&](const std::string& directory) {
        for (const std::string& name : listDirectory(directory)) {
            std::string path = (directory == "/" ? "" : directory) + "/" + name;
            if (isDirectory(path)) {
                if (!startsWith(name, ".")) visit(path);
            } else if (isFile(path) && endsWith(name, ".az")) {
                found.push_back(canonical(path));
            }
        }
    };
    if (isDirectory(dir)) visit(dir);
    std::sort(found.begin(), found.end(), [](const std::string& a, const std::string& b) { return compareUtf16(a, b) < 0; });
    return found;
}

namespace {

/** [path] (absolute) without its `.` names, each `..` taking the name before it. */
std::string collapsed(const std::string& path) {
    std::vector<std::string> names;
    std::string root = "/";
#ifdef _WIN32
    if (path.size() >= 3 && path[1] == ':') root = path.substr(0, 3);
    else if (startsWith(path, "//")) root = "//";
#endif
    for (const std::string& name : split(root == "/" ? path : path.substr(root.size()), "/")) {
        if (name.empty() || name == ".") continue;
        if (name == "..") {
            if (!names.empty()) names.pop_back();
        } else {
            names.push_back(name);
        }
    }
    return root + join(names, "/");
}

}  // namespace

std::string PackageHost::canonical(const std::string& path) {
    std::string whole = absolutePath(path);
    if (std::optional<std::string> resolved = canonicalPath(whole)) return *resolved;
    // The longest part that exists is resolved; the names after it stay.
    for (size_t slash = whole.rfind('/'); slash != std::string::npos && slash > 0; slash = whole.rfind('/', slash - 1)) {
        if (std::optional<std::string> resolved = canonicalPath(whole.substr(0, slash))) return collapsed(*resolved + whole.substr(slash));
    }
    return collapsed(whole);
}

ProcessOutput PackageHost::run(const std::vector<std::string>& command, const std::optional<std::string>& directory) {
    try {
        return captureProcess(command, directory);
    } catch (const CompileFailure& failure) {
        return ProcessOutput{"cannot run " + command.front() + ": " + failure.message, 127};
    }
}

std::string PackageHost::home() {
#ifdef _WIN32
    if(auto home=envVar("USERPROFILE")) return normalizedPath(*home);
#else
    const passwd* user = ::getpwuid(::getuid());
    if (user && user->pw_dir && *user->pw_dir) return user->pw_dir;
#endif
    return envVar("HOME").value_or("/");
}

namespace {

bool isAsciiLetter(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

/** The root [path] starts with: a drive, a share, `/`, or nothing for a relative path. */
std::string rootOf(const std::string& path) {
    if (path.size() >= 3 && isAsciiLetter(path[0]) && path[1] == ':' && path[2] == '/') return path.substr(0, 3);
    if (startsWith(path, "//")) {
        size_t host = path.find('/', 2);
        if (host != std::string::npos && host > 2 && host + 1 < path.size() && path[host + 1] != '/') {
            return path.substr(0, std::min(path.find('/', host + 1), path.size()));
        }
    }
    return startsWith(path, "/") ? "/" : "";
}

bool isWindowsRoot(const std::string& root) { return endsWith(root, ":/") || startsWith(root, "//"); }

std::string withoutTrailingSlashes(std::string path) {
    while (!path.empty() && path.back() == '/') path.pop_back();
    return path;
}

bool sameName(const std::string& a, const std::string& b, bool ignoreCase) {
    if (!ignoreCase) return a == b;
    std::u16string x = units(a);
    std::u16string y = units(b);
    return std::equal(x.begin(), x.end(), y.begin(), y.end(), [](char16_t p, char16_t q) {
        return p == q || uppercaseChar(p) == uppercaseChar(q) || lowercaseChar(uppercaseChar(p)) == lowercaseChar(uppercaseChar(q));
    });
}

std::vector<std::string> namesOf(const std::string& path) {
    std::vector<std::string> names;
    std::string root = "/";
#ifdef _WIN32
    if (path.size() >= 3 && path[1] == ':') root = path.substr(0, 3);
    else if (startsWith(path, "//")) root = "//";
#endif
    for (const std::string& name : split(root == "/" ? path : path.substr(root.size()), "/")) {
        if (!name.empty()) names.push_back(name);
    }
    return names;
}

}  // namespace

std::string Paths::join(const std::string& base, const std::string& relative) {
    std::string path = isWindowsRoot(rootOf(base)) ? replaceAll(relative, "\\", "/") : relative;
    return rootOf(path).empty() ? withoutTrailingSlashes(base) + "/" + path : path;
}

std::string Paths::parent(const std::string& path) {
    std::string root = rootOf(path);
    std::string trimmed = withoutTrailingSlashes(path);
    size_t slash = trimmed.rfind('/');
    std::string parent = slash == std::string::npos ? "" : trimmed.substr(0, slash);
    return parent.size() <= root.size() ? root : parent;
}

std::string Paths::relative(const std::string& base, const std::string& path) {
    std::string baseRoot = rootOf(base);
    std::string pathRoot = rootOf(path);
    bool windows = isWindowsRoot(baseRoot);
    if (!sameName(baseRoot, pathRoot, windows)) return path;
    std::vector<std::string> from = namesOf(base.substr(baseRoot.size()));
    std::vector<std::string> to = namesOf(path.substr(pathRoot.size()));
    size_t common = 0;
    while (common < from.size() && common < to.size() && sameName(from[common], to[common], windows)) common++;
    std::vector<std::string> steps(from.size() - common, "..");
    steps.insert(steps.end(), to.begin() + (std::ptrdiff_t)common, to.end());
    return steps.empty() ? "." : azora::join(steps, "/");
}

}  // namespace azora
