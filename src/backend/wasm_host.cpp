#include "backend/wasm_host.h"

#include "base/failure.h"
#include "base/numbers.h"
#include "base/text.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <unordered_set>
#include <utility>

namespace azora {
namespace WasmHost {
namespace {

/** A regular expression's `\s`: space, tab, line feed, vertical tab, form feed, carriage return. */
bool isPatternSpace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\x0B' || c == '\f' || c == '\r'; }

/** True when the character at [at] ends a line, which a regular expression's `.` does not match. */
bool isLineTerminator(std::string_view s, size_t at) {
    unsigned char c = (unsigned char)s[at];
    if (c == '\n' || c == '\r') return true;
    // U+0085, U+2028, U+2029
    if (c == 0xC2) return at + 1 < s.size() && (unsigned char)s[at + 1] == 0x85;
    if (c == 0xE2) {
        return at + 2 < s.size() && (unsigned char)s[at + 1] == 0x80 &&
               ((unsigned char)s[at + 2] == 0xA8 || (unsigned char)s[at + 2] == 0xA9);
    }
    return false;
}

/** The offset after the character starting at [at]: its lead byte and any continuation bytes. */
size_t afterCharacter(std::string_view s, size_t at) {
    size_t end = at + 1;
    while (end < s.size() && ((unsigned char)s[end] & 0xC0) == 0x80) end++;
    return end;
}

/** Skips `\s+` from [at]; the offset after it, or none when no space is there. */
std::optional<size_t> spaces(std::string_view s, size_t at) {
    size_t end = at;
    while (end < s.size() && isPatternSpace(s[end])) end++;
    if (end == at) return std::nullopt;
    return end;
}

/**
 * The import declaration `(import "env" "<literal>"` at [at], where the
 * literal holds characters other than `"` and `\`, and escapes (`\` and any
 * character but a line end): the literal as written and the offset after its
 * closing quote.
 */
std::optional<std::pair<std::string_view, size_t>> importAt(std::string_view wat, size_t at) {
    static constexpr std::string_view OPEN = "(import";
    if (wat.substr(at, OPEN.size()) != OPEN) return std::nullopt;
    std::optional<size_t> next = spaces(wat, at + OPEN.size());
    if (!next) return std::nullopt;
    static constexpr std::string_view ENV = "\"env\"";
    if (wat.substr(*next, ENV.size()) != ENV) return std::nullopt;
    next = spaces(wat, *next + ENV.size());
    if (!next || *next >= wat.size() || wat[*next] != '"') return std::nullopt;
    size_t start = *next + 1;
    size_t i = start;
    while (i < wat.size()) {
        char c = wat[i];
        if (c == '"') return std::make_pair(wat.substr(start, i - start), i + 1);
        if (c == '\\') {
            if (i + 1 >= wat.size() || isLineTerminator(wat, i + 1)) return std::nullopt;
            i = afterCharacter(wat, i + 1);
        } else {
            i++;
        }
    }
    return std::nullopt;
}

/** A WAT string literal's text: `\xx` is a byte, the rest UTF-8. */
std::string decode(std::string_view literal) {
    if (!contains(literal, '\\')) return std::string(literal);
    std::u16string text = units(literal);
    std::string bytes;
    size_t i = 0;
    while (i < text.size()) {
        char16_t c = text[i];
        if (c != u'\\' || i + 1 >= text.size()) {
            bytes += utf8BytesReplacingLoneSurrogates(encodeUtf8(std::u16string_view(&text[i], 1)));
            i++;
            continue;
        }
        char16_t e = text[i + 1];
        int simple = e == u'n'    ? 0x0A
                     : e == u't'  ? 0x09
                     : e == u'r'  ? 0x0D
                     : e == u'\\' ? 0x5C
                     : e == u'\'' ? 0x27
                     : e == u'"'  ? 0x22
                                  : -1;
        if (simple >= 0) {
            bytes.push_back((char)simple);
            i += 2;
        } else {
            if (i + 3 > text.size()) {
                failWith(FailureKind::IndexOutOfBounds,
                         "begin " + str((long long)(i + 1)) + ", end " + str((long long)(i + 3)) + ", length " +
                             str((long long)text.size()));
            }
            int32_t value = parseIntStrict(encodeUtf8(text.substr(i + 1, 2)), 16);
            bytes.push_back((char)(uint8_t)(value & 0xFF));
            i += 3;
        }
    }
    return encodeUtf8(decodeUtf8(bytes));
}

/** The JavaScript of each printing import the host implements itself. */
const char* printing(std::string_view name) {
    if (name == "_ioReadByte") return "provided.readByte || (() => -2)";
    if (name == "_ioWriteByte") return "provided.writeByte || ((channel, byte) => { const send = channel === 1 ? write : channel === 2 ? provided.writeError : null; "
                                       "if (!send || byte >= 128) return 0; try { send(String.fromCharCode(byte)); return 1 } catch { return 0 } })";
    if (name == "_ioWrite") return "(channel, p) => { const send = channel === 1 ? write : channel === 2 ? provided.writeError : null; "
                                   "if (!send) return 0; try { send(text(p)); return 1 } catch { return 0 } }";
    if (name == "_ioFlush") return "provided.flush || (channel => +(channel === 1 || channel === 2))";
    if (name == "print_i32") return "(x) => write(String(x) + '\\n')";
    if (name == "print_i64") return "(x) => write(x.toString() + '\\n')";
    if (name == "print_f64") return "(x) => write(float(x) + '\\n')";
    if (name == "print_f32") return "(x) => write(float(x) + '\\n')";
    if (name == "print_bool") return "(x) => write((x ? 'true' : 'false') + '\\n')";
    if (name == "trace_stderr") return "(level, msg) => console.error('[' + text(level) + '] ' + text(msg))";
    if (name == "print_str") return "(p) => write(text(p) + '\\n')";
    if (name == "write_i32") return "(x) => write(String(x))";
    if (name == "write_i64") return "(x) => write(x.toString())";
    if (name == "write_f64") return "(x) => write(float(x))";
    if (name == "write_f32") return "(x) => write(float(x))";
    if (name == "write_bool") return "(x) => write(x ? 'true' : 'false')";
    if (name == "write_str") return "(p) => write(text(p))";
    return nullptr;
}

/** The JavaScript of each import that hands `main` its `...args`, which the host holds as their UTF-8 bytes. */
const char* arguments(std::string_view name) {
    if (name == "arg_count") return "() => argumentBytes.length";
    if (name == "arg_size") return "(i) => argumentBytes[i].length";
    if (name == "arg_read") return "(i, p) => new Uint8Array(memory.buffer, p, argumentBytes[i].length).set(argumentBytes[i])";
    return nullptr;
}

/**
 * [text] as a JavaScript string literal that cannot end early: everything but
 * letters, digits and `_$.-` is a `\uXXXX` escape. An import's name can be any
 * string (`@foreignName("…")`), and the host is evaluated, so no name may be
 * able to write code into it.
 */
std::string jsString(std::string_view text) {
    static constexpr char HEX[] = "0123456789abcdef";
    std::string out = "\"";
    for (char16_t c : units(text)) {
        bool plain = (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z') || (c >= u'0' && c <= u'9') || c == u'_' ||
                     c == u'$' || c == u'.' || c == u'-';
        if (plain) {
            out.push_back((char)c);
        } else {
            out += "\\u";
            out.push_back(HEX[(c >> 12) & 0xF]);
            out.push_back(HEX[(c >> 8) & 0xF]);
            out.push_back(HEX[(c >> 4) & 0xF]);
            out.push_back(HEX[c & 0xF]);
        }
    }
    out.push_back('"');
    return out;
}

}  // namespace

std::vector<std::string> importsOf(std::string_view wat) {
    std::vector<std::string> names;
    std::unordered_set<std::string> seen;
    size_t at = 0;
    while (at < wat.size()) {
        std::optional<std::pair<std::string_view, size_t>> found = importAt(wat, at);
        if (!found) {
            at++;
            continue;
        }
        std::string name = decode(found->first);
        if (seen.insert(name).second) names.push_back(std::move(name));
        at = found->second;
    }
    return names;
}

bool provides(std::string_view name) { return printing(name) || arguments(name); }

std::string glue(const std::vector<std::string>& imports) {
    bool takesArguments = std::find(imports.begin(), imports.end(), "arg_count") != imports.end();
    std::string out;
    out += takesArguments ? "(function azoraHost(write, provided, args) {\n" : "(function azoraHost(write, provided) {\n";
    out += "  // Generated by the Azora compiler for this module; do not edit.\n";
    out += "  provided = provided || {}\n";
    out += "  let memory = null\n";
    if (takesArguments) {
        out += "  // main's arguments, each as a String's UTF-8 bytes.\n";
        out += "  const argumentBytes = (args || []).map((argument) => new TextEncoder().encode(argument))\n";
    }
    out += "  const decoder = new TextDecoder()\n";
    out += "  // A String is its byte length, then its UTF-8 bytes.\n";
    out += "  const text = (p) => decoder.decode(new Uint8Array(memory.buffer, p + 4, new "
           "DataView(memory.buffer).getInt32(p, true)))\n";
    out += "  const float = (x) => Number.isInteger(x) ? x.toFixed(1) : String(x)\n";
    out += "  const missing = (name) => () => { throw new Error(\"the host provides no '\" + name + \"', which this "
           "program imports\") }\n";
    out += "  const env = {\n";
    for (const std::string& name : imports) {
        std::string quoted = jsString(name);
        if (const char* body = printing(name)) {
            out += "    " + quoted + ": " + body + ",\n";
        } else if (const char* body = takesArguments ? arguments(name) : nullptr) {
            out += "    " + quoted + ": " + body + ",\n";
        } else {
            out += "    " + quoted + ": provided[" + quoted + "] || missing(" + quoted + "),\n";
        }
    }
    out += "  }\n";
    out += "  return {\n";
    out += "    imports: { env },\n";
    out += "    attach(instance) { memory = instance.exports.memory },\n";
    out += "    text,\n";
    out += "  }\n";
    out += "})";
    return out;
}

std::string glueFor(std::string_view wat) { return glue(importsOf(wat)); }

}  // namespace WasmHost
}  // namespace azora
