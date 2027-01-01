// See toolchain.h.
#include "driver/toolchain.h"

#include "base/fs.h"
#include "base/text.h"

#include <unistd.h>

namespace azora {

namespace {

bool isWordChar(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }

bool isExecutableFile(const std::string& path) {
#ifdef _WIN32
    return isFile(path);
#else
    return isFile(path) && ::access(path.c_str(), X_OK) == 0;
#endif
}

}  // namespace

std::optional<std::string> findClang() {
    std::optional<std::string> override = envVar("AZORA_CLANG");
    std::string name = override && !isBlank(*override) ? *override : "clang";
#ifdef _WIN32
    if(!endsWith(name,".exe")) name+=".exe";
    const char* separator=";";
#else
    const char* separator=":";
#endif
    std::vector<std::string> folders;
    for (const std::string& folder : split(envVar("PATH").value_or(""), separator)) {
        size_t from = folder.find_first_not_of('"');
        size_t to = folder.find_last_not_of('"');
        std::string unquoted = from == std::string::npos ? "" : folder.substr(from, to - from + 1);
        if (!unquoted.empty()) folders.push_back(unquoted);
    }
    if (isExecutableFile(name)) return absolutePath(name);
    if (substringAfterLast(normalizedPath(name), "/") == name) {
        for (const std::string& folder : folders) {
            std::string candidate = normalizedPath(folder + "/" + name);
            if (isExecutableFile(candidate)) return absolutePath(candidate);
        }
    }
    return std::nullopt;
}

std::vector<std::string> systemLinkFlags() {
#ifdef _WIN32
    return {"-lwinpthread"};
#elif defined(__linux__)
    return {"-lm", "-pthread"};
#else
    return {};
#endif
}

std::vector<std::string> testSymbols(const std::string& llvm) {
    std::vector<std::string> symbols;
    const std::string head = "define void @";
    for (size_t start : lineStarts(llvm)) {
        if (llvm.compare(start, head.size(), head) != 0) continue;
        size_t at = start + head.size();
        if (llvm.compare(at, 5, "test_") != 0) continue;
        size_t end = at + 5;
        auto symbolChar = [](char c) { return isWordChar(c) || c == '.' || c == '$'; };
        while (end < llvm.size() && symbolChar(llvm[end])) end++;
        if (end == at + 5) continue;
        // A greedy name gives characters back only to an opening `(`, which no name holds.
        if (llvm.compare(end, 2, "()") != 0) continue;
        symbols.push_back(llvm.substr(at, end - at));
    }
    return symbols;
}

std::string withRenamedMain(const std::string& llvm) {
    const std::string userMain = "define i32 @main(";
    std::string body;
    size_t copied = 0;
    for (size_t start : lineStarts(llvm)) {
        if (llvm.compare(start, userMain.size(), userMain) != 0) continue;
        body.append(llvm, copied, start - copied);
        body += "define i32 @__az_user_main(";
        copied = start + userMain.size();
    }
    body.append(llvm, copied, std::string::npos);
    return body;
}

}  // namespace azora
