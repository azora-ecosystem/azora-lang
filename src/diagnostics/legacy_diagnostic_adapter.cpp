// Structured diagnostics for text messages (see legacy_diagnostic_adapter.h).
#include "diagnostics/legacy_diagnostic_adapter.h"

#include "base/chars.h"
#include "base/text.h"

#include <regex>

namespace azora {

namespace {

const std::regex& useAfterTakePattern() {
    static const std::regex pattern(R"(use of taken value '([^']+)' - its ownership transferred at line (\d+))");
    return pattern;
}

const std::regex& typeMismatchPattern() {
    static const std::regex pattern(
        R"((?:type mismatch(?::| in '[^']+': declared)|return type mismatch: expected)\s*([^;]+?)(?: but (?:initializer is|got)|, found)\s*(.+?)(?:$|;))");
    return pattern;
}

const std::regex& unusedVariablePattern() {
    static const std::regex pattern(R"(variable '([^']+)' in function '([^']+)' is never used)");
    return pattern;
}

const std::regex& expectedTokenPattern() {
    static const std::regex pattern(R"(Expected '([^']+)')", std::regex::ECMAScript | std::regex::icase);
    return pattern;
}

bool isAsciiDigit(char16_t c) { return c >= u'0' && c <= u'9'; }
/** A word character as a word boundary sees it: ASCII letters, digits and `_`. */
bool isWordChar(char16_t c) { return (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z') || isAsciiDigit(c) || c == u'_'; }
bool isIdentifierStart(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'; }
bool isIdentifierPart(char c) { return isIdentifierStart(c) || (c >= '0' && c <= '9'); }

/** The digits as an Int, or none when they overflow one. */
std::optional<int32_t> intOf(std::u16string_view digits) {
    int64_t value = 0;
    for (char16_t c : digits) {
        value = value * 10 + (c - u'0');
        if (value > INT32_MAX) return std::nullopt;
    }
    return (int32_t)value;
}

/**
 * The line a message names: the number after the first `line ` that starts a
 * word, else after the first `at line `. Either is the first match only; a
 * number too large for an Int names no line.
 */
std::optional<int32_t> namedLine(const std::string& message) {
    std::u16string text = decodeWtf8(message);
    auto digitsAfter = [&](size_t at) -> std::optional<std::u16string_view> {
        size_t end = at;
        while (end < text.size() && isAsciiDigit(text[end])) end++;
        if (end == at) return std::nullopt;
        return std::u16string_view(text).substr(at, end - at);
    };
    for (size_t at = text.find(u"line "); at != std::u16string::npos; at = text.find(u"line ", at + 1)) {
        if (at > 0 && isWordChar(text[at - 1])) continue;
        if (auto digits = digitsAfter(at + 5)) {
            if (auto line = intOf(*digits)) return line;
            break;
        }
    }
    for (size_t at = text.find(u"at line "); at != std::u16string::npos; at = text.find(u"at line ", at + 1)) {
        if (auto digits = digitsAfter(at + 8)) return intOf(*digits);
    }
    return std::nullopt;
}

/** The symbol a message quotes: the last segment of the first `'a::b::c'` it writes. */
std::optional<std::string> quotedSymbol(const std::string& message) {
    for (size_t open = message.find('\''); open != std::string::npos; open = message.find('\'', open + 1)) {
        size_t at = open + 1;
        size_t segment = at;
        bool matched = false;
        while (at < message.size() && isIdentifierStart(message[at])) {
            segment = at;
            while (at < message.size() && isIdentifierPart(message[at])) at++;
            if (at < message.size() && message[at] == '\'') {
                matched = true;
                break;
            }
            if (message.compare(at, 2, "::") != 0) break;
            at += 2;
        }
        if (matched) return message.substr(segment, at - segment);
    }
    return std::nullopt;
}

/** The [start, end) of one-based [oneBasedLine] (the first line when none), without its line break. */
std::pair<int32_t, int32_t> lineBounds(const std::u16string& text, std::optional<int32_t> oneBasedLine) {
    int32_t target = std::max(oneBasedLine.value_or(1), 1);
    int32_t line = 1;
    size_t start = 0;
    size_t index = 0;
    while (index < text.size() && line < target) {
        if (text[index] == u'\n') {
            line++;
            start = index + 1;
        }
        index++;
    }
    size_t newline = text.find(u'\n', start);
    size_t end = newline == std::u16string::npos ? text.size() : newline;
    if (end > start && text[end - 1] == u'\r') end--;
    return {(int32_t)start, (int32_t)end};
}

/** [symbol] on the named line, or the whole line when it is not there. */
LabeledSpan primarySpan(const SourceUnit& source, const std::u16string& text, std::optional<int32_t> oneBasedLine,
                        const std::optional<std::string>& symbol) {
    auto [lineStart, lineEnd] = lineBounds(text, oneBasedLine);
    std::u16string_view lineText = std::u16string_view(text).substr((size_t)lineStart, (size_t)(lineEnd - lineStart));
    int32_t local = 0;
    int32_t length = 0;
    if (symbol) {
        std::u16string written = decodeWtf8(*symbol);
        size_t found = lineText.find(written);
        if (found == std::u16string_view::npos) {
            length = (int32_t)lineText.size();
        } else {
            local = (int32_t)found;
            length = (int32_t)written.size();
        }
    } else {
        length = std::max((int32_t)lineText.size() - local, 0);
    }
    return LabeledSpan{SourceSpan::of(source.id, lineStart + local, lineStart + local + length), std::nullopt};
}

SourceSpan insertionSpan(const SourceUnit& source, const std::u16string& text, std::optional<int32_t> oneBasedLine) {
    int32_t end = lineBounds(text, oneBasedLine).second;
    return SourceSpan::of(source.id, end, end);
}

DiagnosticStage inferStage(const std::string& message, DiagnosticStage fallback) {
    std::string lower = lowercase(message);
    if (startsWith(lower, "unterminated ") || startsWith(lower, "unexpected character ")) return DiagnosticStage::LEXER;
    if (startsWith(lower, "syntax nesting is too deep")) return DiagnosticStage::PARSER;
    if (startsWith(lower, "unexpected token") || startsWith(lower, "expected ") || startsWith(lower, "unexpected end")) return DiagnosticStage::PARSER;
    if (startsWith(lower, "no member ") || startsWith(lower, "no method ")) return DiagnosticStage::SYMBOLS;
    if (startsWith(lower, "spec '") && contains(lower, " cannot be used as a type")) return DiagnosticStage::TYPES;
    if (startsWith(lower, "integer ") || startsWith(lower, "arg ")) return DiagnosticStage::TYPES;
    if (contains(lower, "standard library") || contains(lower, "configuration")) return DiagnosticStage::CONFIGURATION;
    if (contains(lower, "import") || contains(lower, "module")) return DiagnosticStage::MODULE_LOADING;
    if (startsWith(message, "Expected") || contains(lower, "expected token")) return DiagnosticStage::PARSER;
    if (contains(lower, "undefined") || contains(lower, "duplicate")) return DiagnosticStage::SYMBOLS;
    if (contains(lower, "type mismatch") || contains(lower, "cannot assign")) return DiagnosticStage::TYPES;
    if (contains(lower, "borrow")) return DiagnosticStage::BORROWING;
    if (contains(lower, "ownership") || contains(lower, "taken value")) return DiagnosticStage::OWNERSHIP;
    return fallback;
}

// Only the adapter interprets messages from passes that still emit strings.
// Unknown messages retain the general compiler code until the pass has a kind.
const char* legacyCode(const std::string& text, DiagnosticStage stage, DiagnosticSeverity severity) {
    if (severity == DiagnosticSeverity::WARNING) {
        if (contains(text, " is deprecated")) return "AZ-SEM-0003";
        if (contains(text, " is experimental")) return "AZ-SEM-0004";
        if (startsWith(text, "the change to ") && contains(text, " is lost")) return "AZ-SEM-0005";
        return "AZ-SEM-0006";
    }
    if (startsWith(text, "spec '") && contains(text, " cannot be used as a type")) return "AZ-TYP-0005";
    if (contains(text, " does not implement ") || startsWith(text, "no implementation of ")) return "AZ-SEM-0007";
    if (startsWith(text, "cannot mutate ") || startsWith(text, "cannot access ")) return "AZ-SEM-0008";
    switch (stage) {
        case DiagnosticStage::LEXER: return startsWith(text, "Unexpected character ") ? "AZ-LEX-0001" : "AZ-LEX-0002";
        case DiagnosticStage::PARSER: return "AZ-PAR-0001";
        case DiagnosticStage::CONFIGURATION: return "AZ-CFG-0001";
        case DiagnosticStage::MODULE_LOADING: return "AZ-MOD-0001";
        case DiagnosticStage::SYMBOLS:
            if (contains(text, "duplicate")) return "AZ-SYM-0002";
            if (startsWith(text, "no member ") || startsWith(text, "no method ")) return "AZ-SYM-0003";
            return "AZ-SYM-0004";
        case DiagnosticStage::TYPES:
            if (startsWith(text, "arg ")) return "AZ-TYP-0003";
            if (startsWith(text, "integer ")) return "AZ-TYP-0004";
            return "AZ-TYP-0002";
        case DiagnosticStage::BORROWING: return "AZ-BOR-0001";
        case DiagnosticStage::OWNERSHIP: return "AZ-OWN-0001";
        default: return "AZ-CMP-9000";
    }
}

/** [value] with every character that is not a letter or digit as `-`. */
std::string encodeForId(const std::string& value) {
    std::u16string units = decodeWtf8(value);
    for (char16_t& c : units) {
        if (!isLetterOrDigit(c)) c = u'-';
    }
    return encodeUtf8(units);
}

/** [message] without a leading `line N:` and the blanks after it. */
std::string withoutLinePrefix(const std::string& message) {
    if (!startsWith(message, "line ")) return message;
    size_t at = 5;
    size_t digits = at;
    while (digits < message.size() && message[digits] >= '0' && message[digits] <= '9') digits++;
    if (digits == at || digits >= message.size() || message[digits] != ':') return message;
    at = digits + 1;
    while (at < message.size() && (message[at] == ' ' || message[at] == '\t' || message[at] == '\n' || message[at] == '\x0B' ||
                                   message[at] == '\f' || message[at] == '\r')) {
        at++;
    }
    return message.substr(at);
}

bool isInsertableToken(const std::string& token) {
    return token == ")" || token == "]" || token == "}" || token == ">" || token == ":" || token == ",";
}

}  // namespace

namespace LegacyDiagnosticAdapter {

std::optional<int32_t> sourceLine(const std::string& message) { return namedLine(message); }

AzoraDiagnostic convert(const std::string& rawMessage, const SourceUnit& source, DiagnosticSeverity defaultSeverity, DiagnosticStage defaultStage) {
    bool warning = startsWith(rawMessage, "warning:");
    std::string message = trim(removePrefix(rawMessage, "warning:"));
    DiagnosticSeverity severity = warning ? DiagnosticSeverity::WARNING : defaultSeverity;
    std::u16string text = decodeWtf8(source.text);
    std::optional<int32_t> line = namedLine(message);
    std::optional<std::string> symbol = quotedSymbol(message);
    LabeledSpan primary = primarySpan(source, text, line, symbol);

    std::smatch match;
    // A dereference reports the operator's exact one-based UTF-16 column.
    static const std::regex dereference(R"(^line [0-9]+:([0-9]+): (cannot dereference .+)$)");
    if (std::regex_match(message, match, dereference)) {
        auto [start, end] = lineBounds(text, line);
        int32_t column = intOf(decodeWtf8(match[1].str())).value_or(0);
        if (column > 0 && column <= end - start) primary.span = SourceSpan::of(source.id, start + column - 1, start + column);
        return Diagnostics::legacyUnstructured(match[2].str(), DiagnosticStage::TYPES, severity, primary, "AZ-TYP-0006");
    }
    if (std::regex_search(message, match, useAfterTakePattern())) {
        std::string name = match[1].str();
        std::optional<int32_t> takenLine = intOf(decodeWtf8(match[2].str()));
        SourceSpan taken = primarySpan(source, text, takenLine, name).span;
        return Diagnostics::useAfterTake(name, LabeledSpan{primary.span, "used here after transfer"}, taken,
                                         {DiagnosticSuggestion{"use 'lend' when the callee returns ownership"},
                                          DiagnosticSuggestion{"clone explicitly when two independent values are intended"}});
    }

    if (std::regex_search(message, match, typeMismatchPattern())) {
        return Diagnostics::typeMismatch(trim(match[1].str()), trim(match[2].str()), primary);
    }

    if (std::regex_search(message, match, unusedVariablePattern())) {
        std::string name = match[1].str();
        LabeledSpan declaration = primarySpan(source, text, line, name);
        DiagnosticFix fix;
        fix.id = "rename-unused-" + name;
        fix.title = "Rename unused '" + name + "' to '_'";
        fix.applicability = FixApplicability::MACHINE_APPLICABLE;
        fix.preferred = true;
        fix.edits = {SourceEdit{source.id, declaration.span, "_", name, source.version}};
        return Diagnostics::unusedDeclaration(name, "Variable", declaration, {fix});
    }

    if (std::regex_search(message, match, expectedTokenPattern())) {
        std::string expected = match[1].str();
        if (isInsertableToken(expected)) {
            SourceSpan insertion = insertionSpan(source, text, line);
            DiagnosticFix fix;
            fix.id = "insert-" + encodeForId(expected);
            fix.title = "Insert '" + expected + "'";
            fix.applicability = FixApplicability::MACHINE_APPLICABLE;
            fix.preferred = true;
            fix.edits = {SourceEdit{source.id, insertion, expected, std::string(), source.version}};
            return Diagnostics::missingToken(expected, LabeledSpan{insertion, "insert '" + expected + "' here"}, {fix});
        }
    }

    std::string lower = lowercase(message);
    std::optional<std::string> suppression;
    if (contains(lower, "unused")) {
        suppression = "Unused";
    } else if (contains(lower, "deprecated")) {
        suppression = "Deprecated";
    }
    std::string textMessage = withoutLinePrefix(message);
    DiagnosticStage stage = inferStage(textMessage, defaultStage);
    auto diagnostic = Diagnostics::legacyUnstructured(textMessage, stage, severity, primary, legacyCode(textMessage, stage, severity), {}, suppression);
    // Both arguments can call the same accessor on the same line. Its quoted
    // name alone cannot identify either occurrence.
    static const std::regex loans(R"(\(loans at (\d+):(\d+) and (\d+):(\d+)\))");
    if (startsWith(textMessage, "cannot pass ") && std::regex_search(textMessage, match, loans)) {
        auto site = [&](size_t index) -> std::optional<SourceSpan> {
            auto row = intOf(decodeWtf8(match[index].str()));
            auto column = intOf(decodeWtf8(match[index + 1].str()));
            if (!row || !column || *row < 1 || *column < 1) return std::nullopt;
            auto [start, end] = lineBounds(text, row);
            if (*column > end - start) return std::nullopt;
            int32_t begin = start + *column - 1;
            int32_t stop = begin;
            while (stop < end && (isLetterOrDigit(text[stop]) || text[stop] == u'_')) stop++;
            return SourceSpan::of(source.id, begin, std::max(begin + 1, stop));
        };
        if (auto conflict = site(3)) diagnostic.primary.span = *conflict;
        if (auto first = site(1)) diagnostic.related.push_back(RelatedLocation{*first, "first borrow here"});
    }
    return diagnostic;
}

}  // namespace LegacyDiagnosticAdapter

}  // namespace azora
