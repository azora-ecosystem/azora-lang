#include "driver/source_tools.h"

#include "base/failure.h"
#include "base/fs.h"
#include "base/text.h"
#include "frontend/lexer.h"

#include <algorithm>
#include <filesystem>

namespace azora::source {

std::vector<Piece> scan(const std::string& text) {
    Lexer lex(text);
    if (lex.text(0, (int32_t)lex.source.size()) != text) fail("Expected UTF-8 source");
    std::vector<Piece> out;
    bool spaced = false;
    while (!lex.isAtEnd()) {
        lex.start = lex.current;
        lex.startColumn = lex.column;
        int32_t line = lex.line;
        size_t count = lex.tokens.size();
        char16_t first = lex.peek();
        lex.scanToken();
        if (first == u' ' || first == u'\t') {
            spaced = true;
            continue;
        }
        TokenType type = TokenType::EOF_;
        if (first == u'\r' || first == u'\n') type = TokenType::NEWLINE;
        else if (lex.tokens.size() != count) type = lex.tokens.back().type;
        std::string raw = lex.text(lex.start, lex.current);
        // A line comment consumes the CR of a CRLF pair in the compiler lexer.
        if (startsWith(raw, "//") && endsWith(raw, "\r") && !lex.isAtEnd()) raw.pop_back();
        if (startsWith(raw, "/*")) {
            int depth = 1;
            for (size_t i = 2; i + 1 < raw.size(); i++) {
                if (raw[i] == '/' && raw[i + 1] == '*') { depth++; i++; }
                else if (raw[i] == '*' && raw[i + 1] == '/') { depth--; i++; }
            }
            if (depth) fail("Unterminated block comment at line " + str(line));
        }
        out.push_back({type, std::move(raw), line, spaced});
        spaced = false;
    }
    return out;
}

std::vector<std::string> files(const std::string& path) {
    namespace fs = std::filesystem;
    if (entryKind(path) == "File" && endsWith(path, ".az")) return {path};
    if (entryKind(path) != "Directory") fail("Expected an .az file or directory: " + path);
    std::vector<std::string> result;
    try {
        for (fs::recursive_directory_iterator it(path), end; it != end; ++it) {
            auto name = it->path().filename().string();
            if (it->is_symlink()) continue;
            if (it->is_directory()) {
                if (startsWith(name, ".") || name == "build" || name == "dist" || name == "vendor" || name == "node_modules")
                    it.disable_recursion_pending();
            } else if (it->is_regular_file() && endsWith(name, ".az")) {
                result.push_back(it->path().string());
            }
        }
    } catch (const fs::filesystem_error& error) {
        fail(error.what());
    }
    std::sort(result.begin(), result.end());
    if (result.empty()) fail("No .az files in " + path);
    return result;
}

std::string read(const std::string& path) {
    auto bytes = readFile(path);
    if (!bytes) fail("Cannot read " + path);
    return std::move(*bytes);
}

}  // namespace azora::source
