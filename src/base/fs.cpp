#include "base/windows_fs.h"
#include "base/fs.h"

#include "base/failure.h"

#include <cerrno>
#include <climits>
#ifdef _WIN32
#include "base/process.h"
#else
#include <spawn.h>
#include <sys/wait.h>
#endif
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <vector>

#ifndef _WIN32
extern char** environ;
#endif

namespace azora {

std::optional<std::string> readFile(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) return std::nullopt;
    std::string out;
    struct stat info;
    if (::fstat(fd, &info) == 0 && info.st_size > 0) out.reserve((size_t)info.st_size);
    char buffer[1 << 16];
    while (true) {
        ssize_t n = ::read(fd, buffer, sizeof buffer);
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            return std::nullopt;
        }
        if (n == 0) break;
        out.append(buffer, (size_t)n);
    }
    ::close(fd);
    return out;
}

void makeDirectories(const std::string& path) {
    if (path.empty() || isDirectory(path)) return;
    size_t slash = path.find_last_of('/');
    if (slash != std::string::npos && slash > 0) makeDirectories(path.substr(0, slash));
    if (::mkdir(path.c_str(), 0755) != 0 && errno != EEXIST) {
        fail("cannot create directory '" + path + "': " + std::strerror(errno));
    }
}

void writeFile(const std::string& path, const std::string& bytes) {
    size_t slash = path.find_last_of('/');
    if (slash != std::string::npos && slash > 0) makeDirectories(path.substr(0, slash));
    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) fail("cannot write '" + path + "': " + std::strerror(errno));
    size_t written = 0;
    while (written < bytes.size()) {
        ssize_t n = ::write(fd, bytes.data() + written, bytes.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            fail("cannot write '" + path + "': " + std::strerror(errno));
        }
        written += (size_t)n;
    }
    ::close(fd);
}

bool isDirectory(const std::string& path) {
    struct stat info;
    return ::stat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
}

bool isFile(const std::string& path) {
    struct stat info;
    return ::stat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode);
}

std::vector<std::string> listDirectory(const std::string& path) {
    std::vector<std::string> out;
    DIR* dir = ::opendir(path.c_str());
    if (dir == nullptr) return out;
    while (dirent* entry = ::readdir(dir)) {
        if (std::strcmp(entry->d_name, ".") == 0 || std::strcmp(entry->d_name, "..") == 0) continue;
        out.emplace_back(entry->d_name);
    }
    ::closedir(dir);
    return out;
}

bool pathExists(const std::string& path) {
    struct stat info;
    return ::stat(path.c_str(), &info) == 0;
}

void renamePath(const std::string& from, const std::string& to) {
    if (::rename(from.c_str(), to.c_str()) != 0) fail("cannot write '" + to + "': " + std::strerror(errno));
}

void removeAll(const std::string& path) {
    struct stat info;
    if (::lstat(path.c_str(), &info) != 0) return;
    if (S_ISDIR(info.st_mode)) {
        for (const std::string& name : listDirectory(path)) removeAll(path + "/" + name);
        ::rmdir(path.c_str());
    } else {
        ::unlink(path.c_str());
    }
}

int processId() { return (int)::getpid(); }

std::string currentDirectory() {
    char buffer[4096];
    if (::getcwd(buffer, sizeof buffer) == nullptr) return ".";
    return normalizedPath(buffer);
}

std::optional<std::string> envVar(const std::string& name) {
    const char* value = ::getenv(name.c_str());
    if (value == nullptr) return std::nullopt;
    return std::string(value);
}

double nowSeconds() {
    timespec ts;
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

std::string normalizedPath(const std::string& path) {
    std::string out;
    for (char c : path) {
#ifdef _WIN32
        if(c=='\\') c='/';
#endif
        if (c == '/' && !out.empty() && out.back() == '/') continue;
        out += c;
    }
#ifdef _WIN32
    if (out.size()==3 && out[1]==':' && out[2]=='/') return out;
#endif
    if (out.size() > 1 && out.back() == '/') out.pop_back();
    return out;
}

std::string absolutePath(const std::string& path) {
    std::string clean = normalizedPath(path);
#ifdef _WIN32
    if(clean.size()>=3 && clean[1]==':' && clean[2]=='/') return clean;
#endif
    if (!clean.empty() && clean[0] == '/') return clean;
    std::string base = currentDirectory();
    return clean.empty() ? base : normalizedPath(base + "/" + clean);
}

std::optional<std::string> canonicalPath(const std::string& path) {
    char buffer[PATH_MAX];
    if (::realpath(path.c_str(), buffer) == nullptr) return std::nullopt;
    return std::string(buffer);
}

int runProcess(const std::string& program, const std::vector<std::string>& arguments) {
#ifdef _WIN32
    auto command=arguments;
    command.insert(command.begin(),program);
    return runProcessIn(currentDirectory(),command);
#else
    std::vector<char*> argv;
    argv.push_back(const_cast<char*>(program.c_str()));
    for (const std::string& a : arguments) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    pid_t pid = 0;
    int result = ::posix_spawnp(&pid, program.c_str(), nullptr, nullptr, argv.data(), environ);
    if (result != 0) fail("cannot start '" + program + "': error " + std::to_string(result));
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) fail("cannot wait for '" + program + "'");
    }
    if ((status & 127) == 0) return (status >> 8) & 0xFF;
    return 128 + (status & 127);
#endif

}

std::optional<std::string> entryKind(const std::string& path) {
    struct stat info;
    if (::lstat(path.c_str(), &info) != 0) return std::nullopt;
    switch (info.st_mode & S_IFMT) {
        case S_IFREG: return "File";
        case S_IFDIR: return "Directory";
        case S_IFLNK: return "Symlink";
        default: return "Other";
    }
}

std::optional<std::string> createTemporaryDirectory(const std::string& prefix) {
    if (prefix.find('/') != std::string::npos || prefix.find('\0') != std::string::npos) return std::nullopt;
    std::string base = "/tmp";
#ifdef _WIN32
    if(auto temp=getenv("TEMP")) base=normalizedPath(temp);
#endif
    if (const char* tmpdir = std::getenv("TMPDIR")) {
        base = tmpdir;
        while (!base.empty() && base.back() == '/') base.pop_back();
    }
    std::string pattern = base + "/" + prefix + "-XXXXXX";
    std::vector<char> buffer(pattern.begin(), pattern.end());
    buffer.push_back('\0');
    if (::mkdtemp(buffer.data()) == nullptr) return std::nullopt;
    return std::string(buffer.data());
}

namespace {

/** The reason the last call failed, by errno. */
std::string errorName() {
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

std::optional<std::string> writeWhole(const std::string& path, const std::string& bytes) {
    FILE* file = std::fopen(path.c_str(), "wb");
    if (file == nullptr) return errorName();
    std::optional<std::string> error;
    if (!bytes.empty() && std::fwrite(bytes.data(), 1, bytes.size(), file) != bytes.size()) error = "WriteFailed";
    if (std::fclose(file) != 0) error = errorName();
    return error;
}

}  // namespace

std::optional<std::string> replaceFile(const std::string& path, const std::string& bytes) {
    // The temporary file is made in the destination directory, so the rename stays on one filesystem.
    std::string pattern = path + ".azora-XXXXXX";
    std::vector<char> buffer(pattern.begin(), pattern.end());
    buffer.push_back('\0');
    int descriptor = ::mkstemp(buffer.data());
    if (descriptor < 0) return errorName();
    ::close(descriptor);
    std::string temporary(buffer.data());
    if (std::optional<std::string> error = writeWhole(temporary, bytes)) {
        ::unlink(temporary.c_str());
        return error;
    }
#ifdef _WIN32
    if (!MoveFileExA(temporary.c_str(),path.c_str(),MOVEFILE_REPLACE_EXISTING)) {
#else
    if (::rename(temporary.c_str(), path.c_str()) != 0) {
#endif
        std::string failure = errorName();
        ::unlink(temporary.c_str());
        return failure;
    }
    return std::nullopt;
}

}  // namespace azora
