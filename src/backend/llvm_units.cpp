// Splitting an LLVM module into separately compiled parts (see llvm_units.h).
#include "backend/llvm_units.h"

#include "base/chars.h"
#include "base/failure.h"
#include "base/text.h"

#include <algorithm>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace azora {
namespace LlvmUnits {

namespace {

const char* const LINKAGES[] = {"private ", "internal ", "linkonce_odr ", "linkonce ", "weak_odr ", "weak ", "external "};

/** A `@` or `%` name used in a stretch of text: [start] is the sigil's byte offset. */
struct Use {
    size_t start = 0;
    size_t end = 0;
    std::string name;
    bool symbol = false;
};

/** A top-level definition: a whole `define … { … }` or one line. */
struct Item {
    std::string name;
    std::string text;
    std::vector<Use> uses;
};

/**
 * Whether the character at byte [at] of UTF-8 [text] can continue a name
 * (a letter, a digit, or one of `._$-`); [length] gets the bytes it spans. A
 * character outside the Basic Multilingual Plane never continues a name.
 */
bool continuesNameAt(const std::string& text, size_t at, size_t& length) {
    unsigned char b = (unsigned char)text[at];
    if (b < 0x80) {
        length = 1;
        return isLetterOrDigit((char16_t)b) || b == '.' || b == '_' || b == '$' || b == '-';
    }
    size_t n = b >= 0xF0 ? 4 : b >= 0xE0 ? 3 : b >= 0xC0 ? 2 : 1;
    if (n == 1 || at + n > text.size()) {
        length = 1;
        return false;
    }
    uint32_t cp = b & (n == 2 ? 0x1F : n == 3 ? 0x0F : 0x07);
    for (size_t i = 1; i < n; i++) cp = (cp << 6) | ((unsigned char)text[at + i] & 0x3F);
    length = n;
    if (cp >= 0x10000) return false;
    return isLetterOrDigit((char16_t)cp);
}

/** The first 80 UTF-16 units of [line], for error messages. */
std::string take80(const std::string& line) {
    std::u16string units = decodeWtf8(line);
    if (units.size() > 80) units.resize(80);
    return encodeUtf8(units);
}

/** True when [text]'s last UTF-16 unit is a digit. */
bool endsWithDigit(const std::string& text) {
    if (text.empty()) return false;
    unsigned char last = (unsigned char)text.back();
    if (last < 0x80) return isDigit((char16_t)last);
    std::u16string units = decodeWtf8(text);
    return !units.empty() && isDigit(units.back());
}

/** [text] without its trailing digits. */
std::string trimEndDigits(const std::string& text) {
    bool ascii = std::all_of(text.begin(), text.end(), [](char c) { return (unsigned char)c < 0x80; });
    if (ascii) {
        size_t end = text.size();
        while (end > 0 && isDigit((char16_t)(unsigned char)text[end - 1])) end--;
        return text.substr(0, end);
    }
    std::u16string units = decodeWtf8(text);
    size_t end = units.size();
    while (end > 0 && isDigit(units[end - 1])) end--;
    return encodeUtf8(std::u16string_view(units).substr(0, end));
}

/** [names] in string order (by UTF-16 unit). */
std::vector<std::string> sorted(std::vector<std::string> names) {
    std::sort(names.begin(), names.end(), [](const std::string& a, const std::string& b) { return compareUtf16(a, b) < 0; });
    return names;
}

bool allIn(const std::string& s, size_t from, size_t to, bool (*accept)(char)) {
    if (from >= to) return false;
    for (size_t i = from; i < to; i++) {
        if (!accept(s[i])) return false;
    }
    return true;
}

bool isLowerAscii(char c) { return c >= 'a' && c <= 'z'; }
bool isDigitAscii(char c) { return c >= '0' && c <= '9'; }
bool isWordAscii(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || isDigitAscii(c) || c == '_'; }

/** [s] is `<lowers>_<digits>` from [from] to its end. */
bool lowersThenNumber(const std::string& s, size_t from) {
    size_t underscore = s.find('_', from);
    if (underscore == std::string::npos) return false;
    return allIn(s, from, underscore, isLowerAscii) && allIn(s, underscore + 1, s.size(), isDigitAscii);
}

/** [s] from [from] is `<word chars>*<suffix><digits>`, the digits running to its end. */
bool wordThenSuffixNumber(const std::string& s, size_t from, const std::string& suffix) {
    size_t end = s.size();
    size_t digits = end;
    while (digits > from && isDigitAscii(s[digits - 1])) digits--;
    if (digits == end) return false;
    if (digits - from < suffix.size() || s.compare(digits - suffix.size(), suffix.size(), suffix) != 0) return false;
    for (size_t i = from; i < digits; i++) {
        if (!isWordAscii(s[i])) return false;
    }
    return true;
}

/** A type the code generator numbers over the program (`%azora.lambda.ctx.7`): it ends in `.<digits>`. */
bool endsWithDotNumber(const std::string& name) {
    size_t end = name.size();
    size_t digits = end;
    while (digits > 0 && isDigitAscii(name[digits - 1])) digits--;
    return digits < end && digits > 0 && name[digits - 1] == '.';
}

struct Splitter {
    explicit Splitter(const std::string& module);

    const std::string& module;
    OrderedMap<std::string, Item> functions;
    OrderedMap<std::string, Item> types;
    OrderedMap<std::string, std::string> declarations;
    /** Variables, `appending` arrays and aliases: one definition, in GLOBALS. */
    OrderedMap<std::string, Item> shared;
    /** `private`/`internal` and `linkonce_odr` constants: copied into each part that uses them. */
    OrderedMap<std::string, Item> constants;
    /** The `linkonce_odr` ones: the linker makes one of the copies, so each keeps its name. */
    OrderedSet<std::string> linked;
    /** What the accesses of every part are tagged with. */
    std::string metadata;
    /** Set while splitting only some functions out (splitOnly). */
    bool partial = false;
    /** Functions written the same for any program: kept as `linkonce_odr` copies by splitOnly's parts. */
    OrderedSet<std::string> helpers;

    std::string definedName(const std::string& line);
    std::vector<Use> uses(const std::string& text);
    Listing listing();
    bool copied(const std::string& name) { return isCopied(name); }
    bool runtime(const std::string& name);
    bool numberedType(const std::string& name) { return startsWith(name, "azora.") && endsWithDotNumber(name); }
    std::vector<Part> split(int32_t parts, const OrderedSet<std::string>* placed);
    std::string render(const std::string& title, const std::vector<std::string>& roots, bool includeShared);
    std::string sharedDefinition(const std::string& line, const std::string& name);
    std::string withLinkage(const std::string& definition, const std::string& linkage);
    std::string declarationOf(const std::string& definition);
    std::string externalOf(const std::string& definition);
    std::string readType(const std::string& text);
    std::vector<std::string> splitTopLevel(const std::string& text);
};

Splitter::Splitter(const std::string& module) : module(module) {
    size_t at = 0;
    while (at < module.size()) {
        size_t end = module.find('\n', at);
        if (end == std::string::npos) end = module.size();
        std::string line = module.substr(at, end - at);
        if (isBlank(line) || startsWith(line, ";")) {
            // nothing
        } else if (startsWith(line, "define ")) {
            // A body ends at the first `}` that starts a line, unless the whole
            // definition is this one line.
            if (!endsWith(trimEnd(line), "}")) {
                size_t close = end;
                while (close < module.size() && !(module[close] == '\n' && module.compare(close + 1, 1, "}") == 0)) {
                    close = module.find('\n', close + 1);
                    if (close == std::string::npos) close = module.size();
                }
                if (close >= module.size()) fail("cannot split the LLVM module: '" + take80(line) + "' has no closing brace");
                end = module.find('\n', close + 1);
                if (end == std::string::npos) end = module.size();
            }
            std::string text = module.substr(at, end - at) + "\n";
            std::string name = definedName(line);
            if (functions.contains(name)) fail("cannot split the LLVM module: @" + name + " is defined twice");
            functions.set(name, Item{name, text, uses(text)});
        } else if (startsWith(line, "!")) {
            metadata += line + "\n";
        } else if (startsWith(line, "declare ")) {
            declarations.set(definedName(line), line + "\n");
        } else if (startsWith(line, "%") && contains(line, " = type ")) {
            std::string name = line.substr(1, line.find(" = type ") - 1);
            types.set(name, Item{name, line + "\n", uses(line + "\n")});
        } else if (startsWith(line, "@") && contains(line, " = ")) {
            size_t eq = line.find(" = ");
            std::string name = line.substr(1, eq - 1);
            std::string rest = line.substr(eq + 3);
            Item item{name, line + "\n", uses(line + "\n")};
            bool once = startsWith(rest, "linkonce_odr ");
            bool copy = once || startsWith(rest, "private ") || startsWith(rest, "internal ");
            std::string_view kind = rest;
            for (bool more = true; more;) {
                more = false;
                for (std::string_view qualifier : {"private ", "internal ", "linkonce_odr ", "hidden ", "unnamed_addr "}) {
                    if (!startsWith(kind, qualifier)) continue;
                    kind.remove_prefix(qualifier.size());
                    more = true;
                }
            }
            if (copy && startsWith(kind, "constant ")) {
                constants.set(name, std::move(item));
                if (once) linked.add(name);
            } else {
                shared.set(name, std::move(item));
            }
        } else {
            fail("cannot split the LLVM module: unexpected top-level line '" + take80(line) + "'");
        }
        at = end + 1;
    }
}

/** The `@name` a `define`/`declare` line introduces. */
std::string Splitter::definedName(const std::string& line) {
    size_t at = line.find('@');
    if (at == std::string::npos) fail("cannot split the LLVM module: no name in '" + take80(line) + "'");
    size_t end = at + 1;
    size_t length = 0;
    while (end < line.size() && continuesNameAt(line, end, length)) end += length;
    if (end <= at + 1) fail("cannot split the LLVM module: no name in '" + take80(line) + "'");
    return line.substr(at + 1, end - at - 1);
}

/** Every `@` and `%` name in [text], outside comments and quoted strings. */
std::vector<Use> Splitter::uses(const std::string& text) {
    std::vector<Use> found;
    size_t at = 0;
    while (at < text.size()) {
        char c = text[at];
        if (c == ';') {
            size_t next = text.find('\n', at);
            at = next == std::string::npos ? text.size() : next;
        } else if (c == '"') {
            size_t next = text.find('"', at + 1);
            at = next == std::string::npos ? text.size() : next + 1;
        } else if (c == '@' || c == '%') {
            size_t end = at + 1;
            size_t length = 0;
            while (end < text.size() && continuesNameAt(text, end, length)) end += length;
            if (end > at + 1) found.push_back(Use{at, end, text.substr(at + 1, end - at - 1), c == '@'});
            at = end;
        } else {
            at++;
        }
    }
    return found;
}

Listing Splitter::listing() {
    Listing result;
    for (const auto& [name, item] : functions) {
        std::string rest = removePrefix(item.text, "define ");
        if (startsWith(rest, "internal ") || startsWith(rest, "private ")) result.localFunctions.add(name);
    }
    auto trimNewlines = [](std::string s) {
        while (!s.empty() && s.back() == '\n') s.pop_back();
        return s;
    };
    for (const auto& [name, item] : functions) result.functions.set(name, trimNewlines(declarationOf(item.text)));
    for (const OrderedMap<std::string, Item>* map : {&shared, &constants}) {
        for (const auto& [name, item] : *map) {
            result.variables.set(name, trimNewlines(externalOf(item.text)));
            result.variableDefinitions.set(name, trimNewlines(sharedDefinition(item.text, name)));
        }
    }
    for (const auto& [name, item] : types) result.types.set(name, trimNewlines(item.text));
    for (const auto& [name, text] : declarations) result.declarations.set(name, trimNewlines(text));
    return result;
}

/**
 * The compiler's runtime: `linkonce_odr` in each part that calls it. The global
 * initializers are the whole program's, so the parts of a package interface
 * call the program's own rather than keep a copy.
 */
bool Splitter::runtime(const std::string& name) {
    return (startsWith(name, "__azora_") && !copied(name) && !(partial && startsWith(name, "__azora_init_"))) ||
           (partial && helpers.contains(name));
}

std::vector<Part> Splitter::split(int32_t parts, const OrderedSet<std::string>* placed) {
    partial = placed != nullptr;
    std::vector<std::vector<std::string>> owned((size_t)parts);
    for (const auto& [name, _] : functions) {
        if (copied(name) || runtime(name)) continue;
        if (placed && !placed->contains(name)) continue;
        owned[(size_t)partOf(name, parts)].push_back(name);
    }
    std::vector<Part> result;
    for (int32_t index = 0; index < parts; index++) {
        std::vector<std::string> roots = sorted(owned[(size_t)index]);
        std::string number = str(index);
        if (number.size() < 2) number = std::string(2 - number.size(), '0') + number;
        result.push_back(Part{"part-" + number + ".ll", render("; Azora program part " + str(index + 1) + " of " + str(parts), roots, false)});
    }
    result.push_back(Part{GLOBALS, render("; Azora program variables", {}, true)});
    // Nothing the module defined may be left out.
    std::unordered_set<std::string> held;
    for (const auto& names : owned) held.insert(names.begin(), names.end());
    for (const auto& [name, _] : functions) {
        if (!(held.count(name) || copied(name) || runtime(name) || (placed && !placed->contains(name)))) {
            fail("cannot split the LLVM module: @" + name + " was not placed");
        }
    }
    return result;
}

std::string Splitter::render(const std::string& title, const std::vector<std::string>& roots, bool includeShared) {
    std::vector<const Item*> sharedItems;
    if (includeShared) {
        std::vector<std::string> names;
        for (const auto& [name, _] : shared) names.push_back(name);
        for (const std::string& name : sorted(names)) sharedItems.push_back(shared.get(name));
    }
    // The functions this part holds: its own, then the copies they (and its variables) reach.
    std::vector<std::string> held = roots;
    std::unordered_set<std::string> holding(roots.begin(), roots.end());
    auto reach = [&](const Item& item) {
        for (const Use& use : item.uses) {
            if (use.symbol && functions.contains(use.name) && (copied(use.name) || runtime(use.name)) && holding.insert(use.name).second) {
                held.push_back(use.name);
            }
        }
    };
    for (const Item* item : sharedItems) reach(*item);
    size_t next = 0;
    while (next < held.size()) reach(*functions.get(held[next++]));

    // Names given again in this part, numbered in the order the part first uses them.
    std::unordered_map<std::string, std::string> renamed;
    std::unordered_map<std::string, int32_t> counts;
    auto needsRename = [&](const Use& use) {
        if (use.symbol) return (copied(use.name) || (constants.contains(use.name) && !linked.contains(use.name))) && endsWithDigit(use.name);
        return types.contains(use.name) && numberedType(use.name);
    };
    auto key = [](const Use& use) { return std::string(use.symbol ? "@" : "%") + use.name; };
    auto rename = [&](const Use& use) {
        std::string k = key(use);
        if (renamed.count(k)) return;
        std::string family = trimEndDigits(k);
        int32_t number = counts.count(family) ? counts[family] : 0;
        counts[family] = number + 1;
        renamed[k] = trimEndDigits(use.name) + str(number);
    };

    // What the part refers to: constants it copies, types, and what other parts define.
    OrderedSet<std::string> usedConstants;
    OrderedSet<std::string> usedTypes;
    std::unordered_map<std::string, Item> external;
    auto declare = [&](const std::string& name, const std::string& text) {
        if (!external.count(name)) external.emplace(name, Item{name, text, uses(text)});
    };
    auto note = [&](const Item& item) {
        for (const Use& use : item.uses) {
            if (needsRename(use)) rename(use);
            const std::string& name = use.name;
            if (!use.symbol) {
                if (types.contains(name)) usedTypes.add(name);
                continue;
            }
            if (holding.count(name) || (includeShared && shared.contains(name))) {
                // held here
            } else if (constants.contains(name)) {
                usedConstants.add(name);
            } else if (const Item* function = functions.get(name)) {
                declare(name, declarationOf(function->text));
            } else if (const std::string* declaration = declarations.get(name)) {
                declare(name, *declaration);
            } else if (const Item* variable = shared.get(name)) {
                declare(name, externalOf(variable->text));
            } else {
                fail("cannot split the LLVM module: @" + name + " is used but never declared");
            }
        }
    };
    std::vector<const Item*> body;
    for (const std::string& name : held) body.push_back(functions.get(name));
    for (const Item* item : body) note(*item);
    for (const Item* item : sharedItems) note(*item);
    size_t noted = 0;
    while (noted < usedConstants.size()) {
        std::string name = usedConstants.items[noted++];
        note(*constants.get(name));
    }
    // In name order, so the part's numbering never depends on a hash map's.
    auto externalNames = [&] {
        std::vector<std::string> names;
        for (const auto& [name, _] : external) names.push_back(name);
        return sorted(names);
    };
    for (const std::string& name : externalNames()) {
        Item item = external.at(name);
        note(item);
    }
    std::vector<std::string> typeOrder = usedTypes.items;
    noted = 0;
    while (noted < typeOrder.size()) {
        const Item& type = *types.get(typeOrder[noted]);
        for (const Use& use : type.uses) {
            if (use.symbol || !types.contains(use.name)) continue;
            if (needsRename(use)) rename(use);
            if (usedTypes.add(use.name)) typeOrder.push_back(use.name);
        }
        noted++;
    }

    // A name given again must not be one the part already uses as it is.
    std::unordered_set<std::string> kept;
    std::vector<const Item*> declared;
    for (const std::string& name : externalNames()) declared.push_back(&external.at(name));
    auto keep = [&](const Item& item) {
        for (const Use& use : item.uses) {
            if (!needsRename(use)) kept.insert(key(use));
        }
    };
    for (const Item* item : body) keep(*item);
    for (const Item* item : sharedItems) keep(*item);
    for (const Item* item : declared) keep(*item);
    for (const std::string& name : typeOrder) keep(*types.get(name));
    for (const auto& [original, given] : renamed) {
        std::string spelled = original.substr(0, 1) + given;
        if (kept.count(spelled) && spelled != original) {
            fail("cannot split the LLVM module: " + original + " renamed to " + spelled + ", a name the part already uses");
        }
    }

    /** [item] with this part's names. */
    auto written = [&](const Item& item) {
        std::string out;
        out.reserve(item.text.size() + 16);
        size_t from = 0;
        for (const Use& use : item.uses) {
            if (!needsRename(use)) continue;
            out.append(item.text, from, use.start + 1 - from);
            out += renamed.at(key(use));
            from = use.end;
        }
        out.append(item.text, from, std::string::npos);
        return out;
    };

    std::string out;
    out += title;
    out += "\n\n";
    if (!declared.empty()) {
        for (const Item* item : declared) out += written(*item);
        out += '\n';
    }
    if (!typeOrder.empty()) {
        std::vector<std::string> lines;
        for (const std::string& name : typeOrder) lines.push_back(written(*types.get(name)));
        for (const std::string& line : sorted(lines)) out += line;
        out += '\n';
    }
    if (!sharedItems.empty()) {
        for (const Item* item : sharedItems) out += sharedDefinition(written(*item), item->name);
        out += '\n';
    }
    for (const std::string& name : held) {
        std::string linkage = copied(name) ? "internal " : runtime(name) ? "linkonce_odr " : "";
        out += withLinkage(written(*functions.get(name)), linkage);
        out += '\n';
    }
    for (const std::string& name : usedConstants) out += written(*constants.get(name));
    out += metadata;
    return out;
}

/** A variable as GLOBALS defines it: no longer module-local, since functions in other parts use it. */
std::string Splitter::sharedDefinition(const std::string& line, const std::string& name) {
    std::string head = "@" + name + " = ";
    std::string rest = removePrefix(line, head);
    for (const char* linkage : {"private ", "internal "}) rest = removePrefix(rest, linkage);
    return head + rest;
}

/** [definition] with its own linkage replaced by [linkage] (empty: the default, external). */
std::string Splitter::withLinkage(const std::string& definition, const std::string& linkage) {
    std::string rest = removePrefix(definition, "define ");
    for (const char* existing : LINKAGES) {
        if (startsWith(rest, existing)) {
            rest = removePrefix(rest, existing);
            break;
        }
    }
    return "define " + linkage + rest;
}

/** The `declare` for a function another part defines, from its `define` line. */
std::string Splitter::declarationOf(const std::string& definition) {
    std::string header = definition.substr(0, definition.find('\n'));
    std::string rest = removePrefix(header, "define ");
    for (const char* existing : LINKAGES) {
        if (startsWith(rest, existing)) {
            rest = removePrefix(rest, existing);
            break;
        }
    }
    size_t at = rest.find('@');
    size_t open = rest.find('(', at);
    int depth = 0;
    size_t close = open;
    while (close < rest.size()) {
        char c = rest[close];
        if (c == '(' || c == '[' || c == '{' || c == '<') {
            depth++;
        } else if (c == ')' || c == ']' || c == '}' || c == '>') {
            depth--;
            if (depth == 0) break;
        }
        close++;
    }
    std::vector<std::string> params;
    for (const std::string& parameter : splitTopLevel(rest.substr(open + 1, close - open - 1))) {
        std::string last = substringAfterLast(parameter, " ");
        if (parameter != "..." && startsWith(last, "%") && contains(parameter, ' ')) {
            params.push_back(substringBeforeLast(parameter, " "));
        } else {
            params.push_back(parameter);
        }
    }
    return "declare " + rest.substr(0, open) + "(" + join(params, ", ") + ")\n";
}

/** `@x = external global T` for a variable GLOBALS defines. */
std::string Splitter::externalOf(const std::string& definition) {
    std::string name = substringBefore(definition, " = ");
    std::string rest = substringAfter(definition, " = ");
    while (!rest.empty() && rest.back() == '\n') rest.pop_back();
    if (startsWith(rest, "alias ") || contains(rest, " alias ")) fail("cannot split the LLVM module: " + name + " is an alias other parts use");
    for (const char* linkage : LINKAGES) {
        if (startsWith(rest, linkage)) {
            rest = removePrefix(rest, linkage);
            break;
        }
    }
    std::string qualifiers;
    while (true) {
        const char* word = nullptr;
        for (const char* candidate : {"thread_local ", "hidden ", "unnamed_addr ", "local_unnamed_addr "}) {
            if (startsWith(rest, candidate)) {
                word = candidate;
                break;
            }
        }
        if (!word) break;
        if (std::string(word) == "thread_local ") qualifiers += word;
        rest = removePrefix(rest, word);
    }
    std::string kind;
    if (startsWith(rest, "global ")) {
        kind = "global";
    } else if (startsWith(rest, "constant ")) {
        kind = "constant";
    } else {
        fail("cannot split the LLVM module: cannot read the variable " + name);
    }
    std::string type = readType(substringAfter(rest, kind + " "));
    return name + " = external " + qualifiers + kind + " " + type + "\n";
}

/** The LLVM type at the start of [text] (`i8*`, `[3 x i8]`, `void (i8*, i64)*`). */
std::string Splitter::readType(const std::string& text) {
    size_t at = 0;
    auto group = [&] {
        int depth = 0;
        while (at < text.size()) {
            char c = text[at];
            if (c == '(' || c == '[' || c == '{' || c == '<') {
                depth++;
            } else if (c == ')' || c == ']' || c == '}' || c == '>') {
                depth--;
            }
            at++;
            if (depth == 0) return;
        }
    };
    if (text.empty()) failWith(FailureKind::IndexOutOfBounds, "Index 0 out of bounds for length 0");
    char first = text[0];
    if (first == '(' || first == '[' || first == '{' || first == '<') {
        group();
    } else {
        while (at < text.size() && text[at] != ' ' && text[at] != '(' && text[at] != '*') at++;
    }
    while (at < text.size()) {
        if (text[at] == '*') {
            at++;
        } else if (text.compare(at, 2, " (") == 0) {
            at++;
            group();
        } else if (text[at] == '(') {
            group();
        } else {
            break;
        }
    }
    return text.substr(0, at);
}

std::vector<std::string> Splitter::splitTopLevel(const std::string& text) {
    std::vector<std::string> result;
    int depth = 0;
    size_t start = 0;
    for (size_t index = 0; index < text.size(); index++) {
        char c = text[index];
        if (c == '(' || c == '[' || c == '{' || c == '<') {
            depth++;
        } else if (c == ')' || c == ']' || c == '}' || c == '>') {
            depth--;
        } else if (c == ',' && depth == 0) {
            result.push_back(trim(text.substr(start, index - start)));
            start = index + 1;
        }
    }
    std::string tail = text.substr(start);
    if (!isBlank(tail)) result.push_back(trim(tail));
    return result;
}

}  // namespace

std::vector<Part> split(const std::string& module, int32_t parts) {
    if (parts < 1) failArgument("a program is split into at least one part");
    Splitter splitter(module);
    return splitter.split(parts, nullptr);
}

std::vector<Part> splitOnly(const std::string& module, int32_t parts, const OrderedSet<std::string>& placed, const OrderedSet<std::string>& helpers) {
    if (parts < 1) failArgument("a program is split into at least one part");
    Splitter splitter(module);
    splitter.helpers = helpers;
    return splitter.split(parts, &placed);
}

bool isCopied(const std::string& name) {
    if (startsWith(name, "__azora_")) {
        size_t from = 8;
        if (name.compare(from, 5, "drop_") == 0 && lowersThenNumber(name, from + 5)) return true;
        return wordThenSuffixNumber(name, from, "_body_") || wordThenSuffixNumber(name, from, "_entry_");
    }
    if (startsWith(name, "__structural_")) return lowersThenNumber(name, 13);
    if (startsWith(name, "__copy_value_")) return allIn(name, 13, name.size(), isDigitAscii);
    if (startsWith(name, "__type_question_")) return allIn(name, 16, name.size(), isDigitAscii);
    if (startsWith(name, "__enum_")) {
        if (name.compare(7, 6, "value_") == 0) return allIn(name, 13, name.size(), isDigitAscii);
        if (name.compare(7, 5, "case_") == 0) return allIn(name, 12, name.size(), isDigitAscii);
    }
    return false;
}

Listing listing(const std::string& module) {
    Splitter splitter(module);
    return splitter.listing();
}

LiveModule liveModule(const std::string& module, const OrderedSet<std::string>& names, bool patch, bool windows) {
    Splitter parts(module);
    LiveModule result;
    auto& out = result.text;
    // Runtime calls with no equivalent MSVC symbol or a different ABI.
    OrderedSet<std::string> shims;
    if (windows) {
        for (auto name : {"usleep", "getpid", "access", "fseek", "ftell", "printf", "snprintf", "dprintf", "clock_gettime",
                          "pthread_create", "pthread_join"}) {
            if (parts.declarations.contains(name)) shims.add(name);
        }
    }
    for (const auto& [name, text] : parts.declarations) {
        out += shims.contains(name) ? replaceAll(text, "@" + name + "(", "@az_watch_" + name + "(") : text;
    }
    for (const auto& [name, type] : parts.types) {
        out += type.text;
        if (!endsWithDotNumber(name)) result.layout.push_back(type.text);
    }
    OrderedSet<std::string> tls;
    auto global = [&](std::string definition) {
        if (windows) {
            if (patch) definition = replaceAll(definition, " = external ", " = external dllimport ");
            else definition.insert(definition.find(" = ") + 3, "dllexport ");
        }
        out += definition;
    };
    for (const auto& [name, item] : parts.shared) {
        auto declaration = parts.externalOf(item.text);
        result.layout.push_back(declaration);
        if (windows && contains(declaration, " thread_local ")) {
            // COFF cannot import another image's TLS directly. Resolve its
            // address on the calling thread, never once in the loader thread.
            tls.add(name);
            auto accessor = "ptr @__azora_tls." + name + "()";
            if (patch) out += "declare dllimport " + accessor + "\n";
            else out += item.text + "define dllexport " + accessor + " { ret ptr @" + name + " }\n";
        } else global(patch ? declaration : parts.sharedDefinition(item.text, name));
    }
    for (const auto& [name, item] : parts.constants) {
        // Variant tags have pointer identity across modules. Other constants
        // (including text referenced by old frames) belong to their image.
        if (parts.linked.contains(name)) {
            result.layout.push_back(item.text);
            // An ordinary split keeps these hidden within a single linked
            // image. Patches resolve them from the executable at load time.
            global(patch ? parts.externalOf(item.text)
                         : replaceAll(replaceAll(item.text, " = linkonce_odr ", " = "), " = hidden ", " = "));
        } else {
            out += item.text;
        }
    }

    std::vector<std::string> table;
    for (const auto& [name, item] : parts.functions) {
        if (name == "main") {
            result.takesArguments = !contains(parts.declarationOf(item.text), "@main()");
            if (!patch) {
                std::string entry = item.text;
                for (auto it = item.uses.rbegin(); it != item.uses.rend(); ++it) {
                    if (it->symbol && shims.contains(it->name)) entry.insert(it->start + 1, "az_watch_");
                }
                out += entry;
            }
            continue;
        }
        std::string definition = item.text;
        if (windows) {
            OrderedSet<std::string> needed;
            for (auto it = item.uses.rbegin(); it != item.uses.rend(); ++it) {
                if (!it->symbol) continue;
                if (shims.contains(it->name)) definition.insert(it->start + 1, "az_watch_");
                if (!patch || !tls.contains(it->name)) continue;
                definition.replace(it->start, it->end - it->start, "%azora.tls." + it->name);
                needed.add(it->name);
            }
            if (!needed.empty()) {
                auto at = definition.find('\n') + 1;
                auto end = definition.find('\n', at);
                if (endsWith(trim(definition.substr(at, end - at)), ":")) at = end + 1;
                for (const auto& field : needed) {
                    definition.insert(at, "  %azora.tls." + field + " = call ptr @__azora_tls." + field + "()\n");
                }
            }
        }
        if (!names.contains(name)) {
            // Generated helpers, lambdas and task bodies belong to this version.
            out += parts.withLinkage(definition, "internal ");
            continue;
        }
        auto declaration = parts.declarationOf(item.text);
        result.layout.push_back(declaration);
        auto implementation = parts.withLinkage(definition, "internal ");
        implementation.insert(implementation.find('@') + 1, "__azora_live_impl.");
        out += implementation;
        auto slot = std::to_string(table.size());
        table.push_back("ptr @__azora_live_impl." + name);
        if (patch) {
            if (windows) declaration.insert(8, "dllimport ");
            out += declaration;
            continue;
        }
        // Every call, including recursion and function addresses taken in a
        // previous generation, still names the stable trampoline.
        auto ret = substringBefore(removePrefix(declaration, "declare "), " @");
        auto types = parts.splitTopLevel(substringBeforeLast(substringAfter(declaration, "("), ")"));
        std::vector<std::string> params;
        for (const auto& type : types) params.push_back(type + " %a" + std::to_string(params.size()));
        std::string args = "(" + join(params, ", ") + ")";
        out += (windows ? "define dllexport " : "define ") + ret + " @" + name + args + " {\n"
               "  %table = load atomic ptr, ptr @__azora_live acquire, align 8\n"
               "  %slot = getelementptr ptr, ptr %table, i64 " + slot + "\n"
               "  %target = load ptr, ptr %slot\n  ";
        if (ret != "void") out += "%value = ";
        out += "tail call " + ret + " %target" + args + "\n  ret " + ret + (ret == "void" ? "" : " %value") + "\n}\n";
    }
    if (patch) out += windows ? "@__azora_patch = dllexport constant " : "@__azora_patch = constant ";
    else out += "@__azora_initial = internal constant ";
    out += "[" + std::to_string(table.size()) + " x ptr] [" + join(table, ", ") + "]\n";
    if (!patch) out += "@__azora_live = global ptr @__azora_initial, align 8\n";
    out += parts.metadata;
    return result;
}

int32_t partOf(const std::string& name, int32_t parts) {
    uint32_t hash = 2166136261u;
    for (char byte : utf8BytesReplacingLoneSurrogates(name)) hash = (hash ^ (uint32_t)(unsigned char)byte) * 16777619u;
    return (int32_t)(hash % (uint32_t)parts);
}

}  // namespace LlvmUnits
}  // namespace azora
