// Source tooling keeps spelling, comments and physical newlines alongside lexer tokens.
#pragma once

#include "frontend/token.h"

namespace azora::source {

struct Piece {
    TokenType type;
    std::string text;
    int32_t line;
    bool spaced;
    bool comment() const { return type == TokenType::EOF_; }
    bool newline() const { return type == TokenType::NEWLINE; }
};

std::vector<Piece> scan(const std::string& text);
std::vector<std::string> files(const std::string& path);
std::string read(const std::string& path);
std::string format(const std::string& text, int width = 0);
std::string documentation(const std::string& path, const std::string& text, bool validate = false);
std::string hoverDocumentation(const std::string& text, int32_t line);
int docCommand(const std::vector<std::string>& args);
int fmtCommand(const std::vector<std::string>& args);

}  // namespace azora::source
