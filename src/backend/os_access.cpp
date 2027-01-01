#include "base/windows_fs.h"
// See os_access.h. POSIX calls throughout.
#include "backend/os_access.h"

#include "base/failure.h"
#include "base/text.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

namespace azora {

namespace {

/** The `FileError` variant the last failed call's errno names. */
std::string fsError() {
    switch (errno) {
        case ENOENT: return "NotFound";
        case EACCES:
        case EPERM: return "PermissionDenied";
        case EEXIST: return "AlreadyExists";
        case ENOTDIR: return "NotADirectory";
        case EISDIR: return "IsADirectory";
        case ENOTEMPTY: return "DirectoryNotEmpty";
        default: return "ReadFailed";
    }
}

/** Text read from the platform: malformed UTF-8 replaced by U+FFFD. */
std::string platformText(std::string_view bytes) { return encodeUtf8(decodeUtf8(bytes)); }

/** The bytes [text] is written as: each lone surrogate replaced by U+FFFD. */
std::string platformBytes(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); i++) {
        unsigned char c = (unsigned char)text[i];
        if (c == 0xED && i + 2 < text.size() && ((unsigned char)text[i + 1] & 0xE0) == 0xA0) {
            out += "\xEF\xBF\xBD";
            i += 2;
        } else {
            out += (char)c;
        }
    }
    return out;
}

std::optional<std::string> writeFile(const std::string& path, const std::string& bytes, bool append) {
    FILE* file = std::fopen(path.c_str(), append ? "ab" : "wb");
    if (file == nullptr) return fsError();
    std::optional<std::string> error;
    if (!bytes.empty() && std::fwrite(bytes.data(), 1, bytes.size(), file) != bytes.size()) error = "WriteFailed";
    if (std::fclose(file) != 0) error = fsError();
    return error;
}

/** Whether [path] is a directory, symbolic links followed: `/var` and `/tmp` are links on macOS. */
bool isDirectoryAt(const std::string& path) {
    struct stat info {};
    return ::stat(path.c_str(), &info) == 0 && (info.st_mode & S_IFMT) == S_IFDIR;
}

std::string trimEndSlashes(std::string text) {
    while (!text.empty() && text.back() == '/') text.pop_back();
    return text;
}

}  // namespace

FsOutcome<std::string> fsReadBytes(const std::string& path) {
    FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) return FsOutcome<std::string>::failed(fsError());
    struct Closer {
        FILE* file;
        ~Closer() { std::fclose(file); }
    } closer{file};
    if (std::fseek(file, 0, SEEK_END) != 0) return FsOutcome<std::string>::failed(fsError());
    long length = std::ftell(file);
    if (length < 0 || length > INT_MAX) return FsOutcome<std::string>::failed("ReadFailed");
    std::rewind(file);
    std::string bytes((size_t)length, '\0');
    if (!bytes.empty()) {
        size_t read = std::fread(bytes.data(), 1, bytes.size(), file);
        if (read != bytes.size()) return FsOutcome<std::string>::failed("ReadFailed");
    }
    return FsOutcome<std::string>::of(std::move(bytes));
}

FsOutcome<std::string> fsReadText(const std::string& path) {
    FsOutcome<std::string> bytes = fsReadBytes(path);
    if (bytes.value) return FsOutcome<std::string>::of(platformText(*bytes.value));
    return FsOutcome<std::string>::failed(bytes.error.value_or("ReadFailed"));
}

std::optional<std::string> fsWriteText(const std::string& path, const std::string& content, bool append) {
    if (append) return writeFile(path, platformBytes(content), true);
    return fsWriteBytes(path, platformBytes(content));
}

std::optional<std::string> fsWriteBytes(const std::string& path, const std::string& bytes) {
    // Created in the destination directory, so the rename stays on one filesystem.
    std::string pattern = path + ".azora-XXXXXX";
    std::vector<char> buffer(pattern.begin(), pattern.end());
    buffer.push_back('\0');
    int descriptor = ::mkstemp(buffer.data());
    if (descriptor < 0) return fsError();
    ::close(descriptor);
    std::string temporary(buffer.data());
    if (std::optional<std::string> error = writeFile(temporary, bytes, false)) {
        ::unlink(temporary.c_str());
        return error;
    }
    if (std::rename(temporary.c_str(), path.c_str()) != 0) {
        std::string failure = fsError();
        ::unlink(temporary.c_str());
        return failure;
    }
    return std::nullopt;
}

FsOutcome<std::vector<std::string>> fsList(const std::string& path) {
    DIR* directory = ::opendir(path.c_str());
    if (directory == nullptr) return FsOutcome<std::vector<std::string>>::failed(fsError());
    std::vector<std::string> entries;
    std::string prefix = trimEndSlashes(path) + "/";
    while (true) {
        errno = 0;
        struct dirent* entry = ::readdir(directory);
        if (entry == nullptr) break;
        std::string name = platformText(entry->d_name);
        if (name != "." && name != "..") entries.push_back(prefix + name);
    }
    int failure = errno;
    ::closedir(directory);
    if (failure != 0) {
        errno = failure;
        return FsOutcome<std::vector<std::string>>::failed(fsError());
    }
    std::stable_sort(entries.begin(), entries.end(),
                     [](const std::string& a, const std::string& b) { return compareUtf16(a, b) < 0; });
    return FsOutcome<std::vector<std::string>>::of(std::move(entries));
}

FsOutcome<FsInfo> fsStat(const std::string& path) {
    struct stat info {};
    if (::lstat(path.c_str(), &info) != 0) return FsOutcome<FsInfo>::failed(fsError());
    std::string kind;
    switch (info.st_mode & S_IFMT) {
        case S_IFREG: kind = "File"; break;
        case S_IFDIR: kind = "Directory"; break;
        case S_IFLNK: kind = "Symlink"; break;
        default: kind = "Other"; break;
    }
#ifdef _WIN32
    timespec modified{info.st_mtime,0};
#elif defined(__APPLE__)
    auto modified = info.st_mtimespec;
#else
    auto modified = info.st_mtim;
#endif
    return FsOutcome<FsInfo>::of(FsInfo{kind, (int64_t)info.st_size, (int64_t)modified.tv_sec, (int64_t)modified.tv_nsec});
}

bool fsExists(const std::string& path) { return ::access(path.c_str(), F_OK) == 0; }

std::optional<std::string> fsMutate(const std::string& op, const std::string& from, const std::string& to) {
    if (op == "createDirectory") {
        if (::mkdir(from.c_str(), 0755) == 0) return std::nullopt;
        return fsError();
    }
    if (op == "createDirectories") {
        std::string current = !from.empty() && from[0] == '/' ? "/" : "";
        for (const std::string& part : split(from, "/")) {
            if (part.empty()) continue;
            current = current == "/" ? "/" + part : (current.empty() ? part : current + "/" + part);
            if (::mkdir(current.c_str(), 0755) != 0 && errno != EEXIST) return fsError();
            if (!isDirectoryAt(current)) return "NotADirectory";
        }
        return std::nullopt;
    }
    if (op == "remove") {
        if (std::remove(from.c_str()) == 0) return std::nullopt;
        return fsError();
    }
    if (op == "removeAll") {
        FsOutcome<FsInfo> info = fsStat(from);
        if (info.error && *info.error == "NotFound") return std::nullopt;
        if (info.value && info.value->kind == "Directory") {
            FsOutcome<std::vector<std::string>> children = fsList(from);
            if (children.error) return children.error;
            for (const std::string& child : *children.value) {
                if (std::optional<std::string> error = fsMutate("removeAll", child, "")) return error;
            }
            if (::rmdir(from.c_str()) == 0) return std::nullopt;
            return fsError();
        }
        if (::unlink(from.c_str()) == 0) return std::nullopt;
        return fsError();
    }
    if (op == "copyFile") {
        FsOutcome<std::string> data = fsReadBytes(from);
        if (data.value) return fsWriteBytes(to, *data.value);
        return data.error;
    }
    if (op == "rename") {
        if (std::rename(from.c_str(), to.c_str()) == 0) return std::nullopt;
        return fsError();
    }
    return "Unsupported";
}

FsOutcome<std::string> fsTemporaryDirectory() {
    const char* tmpdir = std::getenv("TMPDIR");
    if (tmpdir == nullptr) return FsOutcome<std::string>::of("/tmp");
    return FsOutcome<std::string>::of(trimEndSlashes(platformText(tmpdir)));
}

FsOutcome<std::string> fsCreateTemporaryDirectory(const std::string& prefix) {
    if (prefix.find('/') != std::string::npos || prefix.find('\0') != std::string::npos) {
        return FsOutcome<std::string>::failed("InvalidPath");
    }
    std::string pattern = *fsTemporaryDirectory().value + "/" + prefix + "-XXXXXX";
    std::vector<char> buffer(pattern.begin(), pattern.end());
    buffer.push_back('\0');
    if (::mkdtemp(buffer.data()) == nullptr) return FsOutcome<std::string>::failed(fsError());
    return FsOutcome<std::string>::of(platformText(buffer.data()));
}

FsOutcome<std::string> fsCanonical(const std::string& path) {
    char* resolved = ::realpath(path.c_str(), nullptr);
    if (resolved == nullptr) return FsOutcome<std::string>::failed(fsError());
    std::string text = platformText(resolved);
    std::free(resolved);
    return FsOutcome<std::string>::of(std::move(text));
}

std::optional<std::string> osEnvVar(const std::string& name) {
    const char* value = std::getenv(name.c_str());
    if (value == nullptr) return std::nullopt;
    return platformText(value);
}

bool osSetEnvVar(const std::string& name, const std::string& value) { return ::setenv(name.c_str(), value.c_str(), 1) == 0; }

std::string osCurrentDirectory() {
    char* path = ::getcwd(nullptr, 0);
    if (path == nullptr) fail("cannot read working directory");
    std::string text = platformText(path);
    std::free(path);
    return text;
}

bool osChangeDirectory(const std::string& path) { return ::chdir(path.c_str()) == 0; }

int32_t osProcessId() { return (int32_t)::getpid(); }

OsCommandResult osRunCommand(const std::string& command) {
    // Grouped, so standard error joins the output for the whole command, not only its last part.
    FILE* stream = ::popen(("{ " + command + "\n} 2>&1").c_str(), "r");
    if (stream == nullptr) return OsCommandResult{"", -1, false};
    std::string output;
    char buffer[4096];
    // Each read is decoded on its own, as it arrives.
    while (std::fgets(buffer, sizeof buffer, stream) != nullptr) output += platformText(buffer);
    int status = ::pclose(stream);
    int32_t code = status < 0 ? -1 : ((status & 127) == 0 ? status >> 8 : 128 + (status & 127));
    return OsCommandResult{output, code, true};
}

}  // namespace azora
