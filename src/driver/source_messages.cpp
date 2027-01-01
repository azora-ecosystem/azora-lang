// Human-readable CLI diagnostics. The analysis protocol retains UTF-16 offsets.
#include "driver/compiler.h"

#include "base/chars.h"
#include "base/text.h"
#include "diagnostics/legacy_diagnostic_adapter.h"

#include <algorithm>
#include <cwchar>
#include <locale.h>

namespace azora {
namespace {

// Measure source and underline in the same terminal columns, even after a tab.
// Use a thread-local locale for wcwidth without changing parsing or printing.
#ifdef _WIN32
struct DisplayLocale {};
int wcwidth(wchar_t c) {
    return (c>=0x1100 && c<=0x115f) || (c>=0x2e80 && c<=0xa4cf) || (c>=0xac00 && c<=0xd7a3) ? 2 : 1;
}
#else
struct DisplayLocale {
    locale_t utf8 = newlocale(LC_CTYPE_MASK, "en_US.UTF-8", nullptr);
    locale_t saved = utf8 ? uselocale(utf8) : nullptr;
    ~DisplayLocale() {
        if (saved) uselocale(saved);
        if (utf8) freelocale(utf8);
    }
};

#endif
std::string excerpt(const StringLineIndex& index, const SourceSpan& span) {
    const auto& text = index.text;
    int first = index.position(span.start).line;
    int last = index.position(std::max(span.start, span.endExclusive - 1)).line;
    size_t digits = str(last + 1).size();
    std::string out;
    for (int line = first; line <= last; line++) {
        int begin = index.starts[line];
        int end = line + 1 < (int)index.starts.size() ? index.starts[line + 1] - 1 : (int)text.size();
        if (end > begin && text[end - 1] == u'\r') end--;
        std::string source;
        int column = 0, left = 0, right = 0;
        for (int i = begin; i < end;) {
            int at = i;
            char32_t cp = text[i++];
            if (isHighSurrogate(text[at]) && i < end && isLowSurrogate(text[i])) cp = 0x10000 + ((cp - 0xd800) << 10) + text[i++] - 0xdc00;
            if (cp == '\t') {
                int width = 4 - column % 4;
                source.append(width, ' ');
                column += width;
            } else if (cp < 32 || cp == 127) {
                source += '?';
                column++;
            } else {
                source += encodeUtf8(std::u16string_view(text).substr(at, i - at));
                int width = wcwidth((wchar_t)cp);
                column += width < 0 ? 1 : width;
            }
            if (at < span.start) left = column;
            if (at < span.endExclusive) right = column;
        }
        std::string number = str(line + 1);
        out += "\n" + std::string(digits - number.size(), ' ') + number + " | " + source;
        out += "\n" + std::string(digits, ' ') + " | " + std::string(left, ' ') + "^" + std::string(std::max(0, right - left - 1), '~');
    }
    return out;
}

}  // namespace

std::vector<std::string> CompileResult::messages(const std::string& path, const std::string& source) const {
    const auto& raw = success ? warnings : errors;
    if (raw.empty()) return {};
    DisplayLocale locale;
    SourceUnit unit = Compiler::memoryUnit(source);
    StringLineIndex entryIndex(source);
    std::vector<std::string> lines;
    for (size_t i = 0; i < raw.size(); i++) {
        const SourceUnit* other = i < diagnostics.size() ? diagnosticSources.get(diagnostics[i].primary.span.source) : nullptr;
        std::optional<StringLineIndex> fileIndex;
        if (other) fileIndex.emplace(other->text);
        const auto& index = other ? *fileIndex : entryIndex;
        auto line = LegacyDiagnosticAdapter::sourceLine(raw[i]);
        if (!line || *line < 1 || *line > (int)index.starts.size()) {
            lines.push_back(raw[i]);
            continue;
        }
        auto d = i < diagnostics.size() ? diagnostics[i] : LegacyDiagnosticAdapter::convert(raw[i], unit);
        const auto& span = d.primary.span;
        if ((!other && span.source != unit.id) || span.start < 0 || span.endExclusive > (int)index.text.size() || span.endExclusive < span.start) {
            lines.push_back(raw[i]);
            continue;
        }
        auto start = index.position(span.start, PositionEncoding::UTF32);
        // Keep the original text, including remedies that a shorter protocol summary can omit.
        std::string message = removePrefix(removePrefix(raw[i], "warning: "), "line " + str(*line) + ": ");
        if (const auto* legacy = std::get_if<LegacyUnstructuredDiagnostic>(&d.detail)) message = legacy->message;
        lines.push_back((other ? other->displayPath : path) + ":" + str(start.line + 1) + ":" + str(start.character + 1) + ": " + severityName(d.severity) +
                        ": [" + d.code + "] " + message + excerpt(index, span));
    }
    return lines;
}
}  // namespace azora
