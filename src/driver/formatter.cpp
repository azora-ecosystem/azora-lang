#include "driver/source_tools.h"

#include "base/failure.h"
#include "base/fs.h"
#include "base/text.h"
#include "driver/run_commands.h"

#include <cstdio>
#include <sys/stat.h>

namespace azora::source {
namespace {

using T = TokenType;

bool opens(T t) { return t == T::L_BRACE || t == T::L_PAREN || t == T::L_BRACKET; }
bool closes(T t) { return t == T::R_BRACE || t == T::R_PAREN || t == T::R_BRACKET; }

bool binary(T type) {
    switch (type) {
        case T::EQUAL: case T::EQUAL_EQUAL: case T::BANG_EQUAL: case T::PLUS_EQUAL: case T::MINUS_EQUAL:
        case T::STAR_EQUAL: case T::SLASH_EQUAL: case T::PERCENT_EQUAL: case T::AMP_EQUAL: case T::PIPE_EQUAL:
        case T::CARET_EQUAL: case T::SHIFT_LEFT_EQUAL: case T::SHIFT_RIGHT_EQUAL: case T::SHIFT_RIGHT_UNSIGNED_EQUAL:
        case T::ARROW: case T::FAT_ARROW: case T::AND_AND: case T::OR_OR: case T::QMARK_QMARK:
        case T::LESS_EQUAL: case T::GREATER_EQUAL: case T::SPACESHIP: case T::EXCHANGE:
        case T::SLASH: case T::PERCENT: case T::QMARK_EQUAL: case T::QMARK_PLUS_EQUAL: case T::QMARK_MINUS_EQUAL:
        case T::QMARK_STAR_EQUAL: case T::QMARK_SLASH_EQUAL: case T::QMARK_PERCENT_EQUAL:
            return true;
        default: return false;
    }
}

bool endsValue(T t) {
    return closes(t) || t == T::IDENTIFIER || t == T::INT_LITERAL || t == T::DOUBLE_LITERAL ||
           t == T::STRING_LITERAL || t == T::INTERPOLATED_STRING || t == T::CHAR_LITERAL ||
           t == T::TRUE_ || t == T::FALSE_ || t == T::NULL_;
}

bool needsSpace(const std::vector<Piece>& pieces, size_t i, bool compact) {
    const auto& left = pieces[i - 1];
    const auto& right = pieces[i];
    T a = left.type, b = right.type;
    T prev = i > 1 ? pieces[i - 2].type : T::NEWLINE;
    if (left.comment() || right.comment()) return true;
    if (a == T::OPER || (a == T::R_BRACKET && b == T::EQUAL && prev == T::L_BRACKET)) return right.spaced;
    if (compact && a == T::R_BRACE) return right.spaced;
    if ((compact && (a == T::L_BRACE || b == T::R_BRACE)) ||
        (b == T::L_BRACE && endsWith(left.text, "$"))) return false;
    if (a == T::STAR && (prev == T::DOUBLE_COLON || prev == T::OPER)) return right.spaced;
    // A trailing star can be a pointer type. Require an operand for multiplication.
    if (b == T::STAR && (i + 1 == pieces.size() || pieces[i + 1].newline() || pieces[i + 1].comment() ||
        closes(pieces[i + 1].type) || pieces[i + 1].type == T::L_BRACE || pieces[i + 1].type == T::EQUAL ||
        pieces[i + 1].type == T::COMMA || pieces[i + 1].type == T::STAR)) return right.spaced;
    if (a == T::L_PAREN || a == T::L_BRACKET || b == T::R_PAREN || b == T::R_BRACKET ||
        b == T::SEMICOLON || b == T::COMMA) return false;
    if (a == T::COMMA || a == T::SEMICOLON) return true;
    if (a == T::COLON) {
        // :name must stay attached, including in comma-free argument lists.
        if (prev == T::NEWLINE || opens(prev) || prev == T::COMMA) return right.spaced;
        return true;
    }
    if (b == T::COLON) return closingLevels(a) && right.spaced;
    if (a == T::L_BRACE && b == T::R_BRACE) return false;
    if (b == T::DOUBLE_COLON) {
        if (binary(a) || a == T::RETURN || a == T::THEN || a == T::ELSE || a == T::L_BRACE) return true;
        return right.spaced;
    }
    if (a == T::DOUBLE_COLON || a == T::AT || a == T::QMARK_DOT) return false;
    if (a == T::R_BRACE && (b == T::DOT || b == T::QMARK_DOT)) return false;
    if (b == T::L_BRACE || b == T::R_BRACE || a == T::L_BRACE || a == T::R_BRACE) return true;
    if (binary(a) || binary(b)) return true;
    if (a == T::DOT) return false;
    if (b == T::DOT || b == T::QMARK_DOT) return endsValue(a) ? false : right.spaced;
    if (b == T::L_PAREN) {
        if (a == T::IF || a == T::FOR || a == T::WHILE || a == T::WHEN || a == T::CATCH) return true;
        if (a == T::IDENTIFIER || a == T::R_PAREN) return false;
    }
    auto arithmetic = [](T t) { return t == T::PLUS || t == T::MINUS || t == T::STAR; };
    if (arithmetic(b) && endsValue(a)) return true;
    if (arithmetic(a) && endsValue(prev)) return true;
    // At a physical line break the parser uses adjacency to recognize a signed argument.
    // Generic angles, receiver marks and other overloaded punctuation keep their spacing.
    return right.spaced;
}

}  // namespace

std::string format(const std::string& text) {
    auto pieces = scan(text);
    std::string out;
    const char* newline = contains(text, "\r\n") ? "\r\n" : "\n";
    struct Group { T closing; bool compact; int32_t line; size_t indent; };
    std::vector<Group> groups;
    T previous = T::NEWLINE;
    bool start = true;
    bool closedCompact = false;
    for (size_t i = 0; i < pieces.size(); i++) {
        const Piece& p = pieces[i];
        if (p.newline()) {
            out += newline;
            start = true;
            continue;
        }
        bool compact = !groups.empty() && groups.back().compact;
        size_t indent = groups.empty() ? 0 : groups.back().indent;
        if (closes(p.type)) {
            if (groups.empty() || groups.back().closing != p.type) fail("Unmatched " + p.text + " at line " + str(p.line));
            indent--;
            groups.pop_back();
        }
        if (start) {
            bool chain = p.type == T::DOT && previous == T::R_PAREN;
            if (chain) {
                // A new when arm can also start with a dot after a call.
                for (size_t j = i + 1; j < pieces.size() && !pieces[j].newline(); j++) {
                    if (pieces[j].type == T::ARROW) { chain = false; break; }
                }
            }
            bool continuation = (binary(previous) && previous != T::ARROW) || previous == T::PLUS ||
                                previous == T::MINUS || previous == T::DOT || previous == T::PANIC ||
                                previous == T::COLON || p.type == T::QMARK_DOT || chain;
            out.append((indent + (continuation && !closes(p.type) ? 1 : 0)) * 4, ' ');
        } else if (needsSpace(pieces, i, compact || closedCompact)) {
            out += ' ';
        }
        out += p.text;
        if (opens(p.type)) {
            if (groups.size() >= 512) fail("Source nesting exceeds formatter limit");
            bool tight = p.type == T::L_BRACE && i && (previous == T::DOUBLE_COLON || endsWith(pieces[i - 1].text, "$"));
            // Several groups opened on a single line share one indentation step.
            if (groups.empty() || groups.back().line != p.line) indent++;
            T closing = p.type == T::L_BRACE ? T::R_BRACE : p.type == T::L_PAREN ? T::R_PAREN : T::R_BRACKET;
            groups.push_back({closing, tight, p.line, indent});
        }
        closedCompact = compact && p.type == T::R_BRACE;
        if (!p.comment()) previous = p.type;
        start = false;
    }
    if (!groups.empty()) fail("Unclosed source delimiter");
    if (!start) out += newline;
    // Refuse to merge operators or change any spelling, including comments and literals.
    auto check = scan(out);
    if (!pieces.empty() && !pieces.back().newline() && !check.empty() && check.back().newline()) check.pop_back();
    if (pieces.size() != check.size()) fail("Formatting would change the token stream");
    for (size_t i = 0; i < pieces.size(); i++) {
        if (pieces[i].type != check[i].type || (!pieces[i].newline() && pieces[i].text != check[i].text))
            fail("Formatting would change a token at line " + str(pieces[i].line));
    }
    return out;
}

int fmtCommand(const std::vector<std::string>& args) {
    bool check = false, write = false;
    std::string target;
    for (const auto& arg : args) {
        if (arg == "--check") check = true;
        else if (arg == "--write") write = true;
        else if (target.empty() && (arg == "-" || !startsWith(arg, "-"))) target = arg;
        else {
            std::fputs("Usage: azora fmt <path> [--check | --write]\n", stderr);
            return ExitStatus::USAGE;
        }
    }
    if (target == "-" && !write) {
        std::string input;
        char buffer[8192];
        while (size_t size = std::fread(buffer, 1, sizeof buffer, stdin)) input.append(buffer, size);
        if (std::ferror(stdin)) fail("Cannot read standard input");
        auto formatted = format(input);
        if (check) return input == formatted ? 0 : 1;
        std::fwrite(formatted.data(), 1, formatted.size(), stdout);
        return 0;
    }
    if (target.empty() || target == "-" || (check && write) || (!write && !check && isDirectory(target))) {
        std::fputs("Usage: azora fmt <file.az> or azora fmt <path> (--check | --write)\n", stderr);
        return ExitStatus::USAGE;
    }
    struct Change { std::string path, original, formatted; };
    std::vector<Change> changes;
    for (const auto& path : files(target)) {
        auto original = read(path);
        std::string formatted;
        try {
            formatted = format(original);
        } catch (const CompileFailure& error) {
            fail(path + ": " + error.message);
        }
        if (!check && !write) std::fwrite(formatted.data(), 1, formatted.size(), stdout);
        else if (original != formatted) changes.push_back({path, std::move(original), std::move(formatted)});
    }
    for (const auto& change : changes) {
        if (write) {
            struct stat info{};
            if (::lstat(change.path.c_str(), &info) || !S_ISREG(info.st_mode) || read(change.path) != change.original)
                fail("Source changed during formatting: " + change.path);
            if (auto error = replaceFile(change.path, change.formatted)) fail(change.path + ": " + *error);
            if (::chmod(change.path.c_str(), info.st_mode & 0777)) fail("Cannot restore permissions: " + change.path);
        }
        std::puts(change.path.c_str());
    }
    return check && !changes.empty() ? 1 : 0;
}

}  // namespace azora::source
