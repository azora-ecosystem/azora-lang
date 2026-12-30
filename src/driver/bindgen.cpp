// Clang parses and preprocesses the header. The generated bridge is native
// Azora. A C companion handles aggregate calling conventions and checks layout.
#include "driver/bindgen.h"

#include "base/failure.h"
#include "base/fs.h"
#include "base/process.h"
#include "base/text.h"
#include "driver/toolchain.h"
#include "frontend/lexer.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <map>
#include <set>
#include <type_traits>

namespace azora {
namespace {

const char* help = R"(azora bindgen <header.h> [-o module.az] [options]
  --module NAME        Azora module (default: header stem)
  -I DIR, -D NAME[=V]  C include directory or definition, repeatable
  --strip-prefix TEXT  remove a library prefix from public names
  --rename FILE        one C_name=azoraName or Record.field=name per line
  --only A,B           select declarations and their dependencies
  --shim FILE.c        C layout checks and adapters (default: alongside -o)
By default the Azora source goes to stdout. Compile the C companion with
the same defines and include paths. See DIPs/BRIDGE_DIP.MD.
)";

[[noreturn]] void reject(const std::string& message) { fail("bindgen: " + message); }

// Only objects, lists and scalar spellings are needed from Clang's JSON AST.
// Retain scalar text without ever narrowing an integer to floating point.
struct Node {
    std::string text;
    std::map<std::string, Node> properties;
    std::vector<Node> items;

    const Node& operator[](const std::string& key) const {
        static const Node empty;
        auto found = properties.find(key);
        return found == properties.end() ? empty : found->second;
    }
    const std::string& get(const std::string& key) const { return (*this)[key].text; }
    const std::string& type() const { return (*this)["type"].get("qualType"); }
    const std::vector<Node>& children() const { return (*this)["inner"].items; }
};

struct AstReader {
    const std::string& source;
    size_t cursor = 0;
    char peek() {
        cursor = source.find_first_not_of(" \t\r\n", cursor);
        if (cursor == std::string::npos) reject("truncated Clang AST");
        return source[cursor];
    }
    bool take(char c) {
        if (peek() != c) return false;
        ++cursor;
        return true;
    }
    std::string string() {
        if (!take('"')) reject("expected a JSON string from Clang");
        std::string out;
        while (cursor < source.size()) {
            char c = source[cursor++];
            if (c == '"') return out;
            if (c == '\\') {
                if (cursor == source.size()) break;
                c = source[cursor++];
                // Names and type spellings use ASCII. Escapes in paths or
                // literals are never interpreted as identifiers.
                if (c == 'u') out += '\\';
            }
            out += c;
        }
        reject("unterminated Clang AST string");
    }
    Node read(int depth = 0) {
        if (depth > 256) reject("Clang AST nesting exceeds 256");
        Node out;
        if (take('{')) {
            if (take('}')) return out;
            do {
                std::string key = string();
                if (!take(':')) reject("invalid Clang AST object");
                out.properties.emplace(std::move(key), read(depth + 1));
            } while (take(','));
            if (!take('}')) reject("invalid Clang AST object");
        } else if (take('[')) {
            if (take(']')) return out;
            do { out.items.push_back(read(depth + 1)); } while (take(','));
            if (!take(']')) reject("invalid Clang AST list");
        } else if (peek() == '"') {
            out.text = string();
        } else {
            size_t start = cursor;
            cursor = source.find_first_of(",]} \t\r\n", start);
            if (cursor == start || cursor == std::string::npos) reject("invalid Clang AST value");
            out.text = source.substr(start, cursor - start);
        }
        return out;
    }
};

bool identifier(const std::string& name) {
    if (name.empty() || std::isdigit((unsigned char)name[0])) return false;
    for (unsigned char c : name) if (c != '_' && !std::isalnum(c)) return false;
    return true;
}

struct Options {
    std::string header, output, module, prefix, shim;
    std::vector<std::string> flags;
    std::map<std::string, std::string> overrides;
    std::set<std::string> only;

    std::string name(const std::string& c, const std::string& record = "") const {
        std::string key = record.empty() ? c : record + "." + c;
        auto custom = overrides.find(key);
        std::string result = custom != overrides.end() ? custom->second : record.empty() ? removePrefix(c, prefix) : c;
        if (custom == overrides.end() && contains(result, "_")) {
            std::string joined;
            for (auto part : split(result, "_")) {
                if (part.empty()) continue;
                if (part == uppercase(part)) part = lowercase(part);
                if (!joined.empty()) part[0] = (char)std::toupper((unsigned char)part[0]);
                joined += part;
            }
            result = joined;
        }
        if (!identifier(result) || contains(result, "_")) reject("invalid name for '" + key + "', use --rename");
        if (reservedKeywords().contains(result)) result += "Value";
        return result;
    }
};

Options parse(const std::vector<std::string>& args) {
    Options o;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        auto next = [&]() {
            if (++i == args.size()) reject(a + " needs a value");
            return args[i];
        };
        if (a == "-o") o.output = next();
        else if (a == "--module") o.module = next();
        else if (a == "--shim") o.shim = next();
        else if (a == "--strip-prefix") o.prefix = next();
        else if (a == "--only") {
            for (const auto& n : split(next(), ",")) o.only.insert(n);
        } else if (a == "--rename") {
            auto text = readFile(next());
            if (!text) reject("cannot read name overrides");
            for (const auto& raw : split(*text, "\n")) {
                std::string line = trim(substringBefore(raw, "#"));
                if (line.empty()) continue;
                auto pair = split(line, "=");
                if (pair.size() != 2 || !identifier(trim(pair[1])) || !o.overrides.emplace(trim(pair[0]), trim(pair[1])).second)
                    reject("invalid or duplicate override '" + line + "'");
            }
        } else if (a == "-I" || a == "-D") o.flags.push_back(a + next());
        else if (startsWith(a, "-I") || startsWith(a, "-D")) o.flags.push_back(a);
        else if (startsWith(a, "-") || !o.header.empty()) reject("unexpected argument '" + a + "'");
        else o.header = a;
    }
    if (!isFile(o.header)) reject("expected a readable C header: " + o.header);
    if (o.module.empty()) o.module = o.name(replaceAll(substringBeforeLast(substringAfterLast(o.header, "/"), "."), "-", "_"));
    for (const auto& part : split(o.module, ".")) {
        if (!identifier(part) || contains(part, "_") || reservedKeywords().contains(part)) reject("invalid --module '" + o.module + "'");
    }
    if (!o.output.empty() && o.shim.empty()) o.shim = removeSuffix(o.output, ".az") + ".bindgen.c";
    for (const auto& file : {o.output, o.shim}) {
        if (!file.empty() && canonicalPath(file) == canonicalPath(o.header)) reject("output would overwrite the header");
    }
    if (!o.output.empty() && (absolutePath(o.output) == absolutePath(o.shim) || (isFile(o.output) && canonicalPath(o.output) == canonicalPath(o.shim)))) reject("outputs must be separate files");
    return o;
}

std::string clangOutput(const Options& o, const std::string& path, const std::vector<std::string>& mode) {
    auto clang = findClang();
    if (!clang) reject("Clang is required, set AZORA_CLANG or put clang on PATH");
    std::vector<std::string> command{*clang, "-x", "c", "-std=c11", "-w"};
    command.insert(command.end(), o.flags.begin(), o.flags.end());
    command.insert(command.end(), mode.begin(), mode.end());
    command.push_back(absolutePath(path));
    auto result = captureProcess(command);
    if (result.status != 0) reject(result.output);
    return result.output;
}

// Only literal object-like macros are constants. Do not copy expressions,
// aliases, include guards, function-like macros or compiler built-ins.
std::map<std::string, std::string> macros(const Options& o) {
    std::map<std::string, std::string> constants;
    bool local = false;
    for (const auto& line : split(clangOutput(o, o.header, {"-E", "-dD"}), "\n")) {
        if (startsWith(line, "# ")) {
            local = line.find("\"" + absolutePath(o.header) + "\"") != std::string::npos;
        } else if (startsWith(line, "#undef ")) {
            constants.erase(trim(line.substr(7)));
        } else if (local && startsWith(line, "#define ")) {
            std::string key = substringBefore(line.substr(8), " ");
            if (!identifier(key)) continue;
            constants.erase(key);
            std::string value = trim(line.substr(8 + key.size()));
            while (value.size() >= 2 && value.front() == '(' && value.back() == ')') value = trim(value.substr(1, value.size() - 2));
            if (value.size() >= 2 && value.front() == '"' && value.back() == '"' && value.find_first_of("\"\\$", 1) == value.size() - 1) {
                constants[key] = value;
                continue;
            }
            bool negative = startsWith(value, "-");
            std::string digits = removePrefix(value, "-");
            size_t end = digits.find_last_not_of("uUlL");
            if (end == std::string::npos) continue;
            // Do not turn a token such as 0xffULLsuffix into a constant.
            static const std::set<std::string> suffixes{"", "l", "ll", "u", "ul", "ull", "lu", "llu"};
            if (!suffixes.count(lowercase(digits.substr(end + 1)))) continue;
            digits.resize(end + 1);
            int base = startsWith(digits, "0x") || startsWith(digits, "0X") ? 16 : startsWith(digits, "0") ? 8 : 10;
            if (base == 16) digits.erase(0, 2);
            uint64_t number = 0;
            auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), number, base);
            if (parsed.ec == std::errc{} && parsed.ptr == digits.data() + digits.size() && number <= INT64_MAX)
                constants[key] = (negative ? "-" : "") + std::to_string(number);
        }
    }
    return constants;
}

struct Type {
    std::string az;
    size_t bytes;
    bool record = false;
    bool callback = false;
    bool address = false;
};

const std::map<std::string, Type> scalars = {
    {"void", {"Unit", 0}}, {"_Bool", {"Bool", 1}}, {"bool", {"Bool", 1}},
    {"char", {std::is_signed_v<char> ? "Byte" : "UByte", 1}}, {"signed char", {"Byte", 1}}, {"unsigned char", {"UByte", 1}},
    {"short", {"Short", 2}}, {"unsigned short", {"UShort", 2}}, {"int", {"Int", 4}}, {"unsigned int", {"UInt", 4}},
    {"long", {sizeof(long) == 8 ? "Long" : "Int", sizeof(long)}}, {"unsigned long", {sizeof(long) == 8 ? "ULong" : "UInt", sizeof(long)}},
    {"long long", {"Long", 8}}, {"unsigned long long", {"ULong", 8}}, {"float", {"Float", 4}}, {"double", {"Double", 8}},
    {"int8_t", {"Byte", 1}}, {"uint8_t", {"UByte", 1}}, {"int16_t", {"Short", 2}}, {"uint16_t", {"UShort", 2}},
    {"int32_t", {"Int", 4}}, {"uint32_t", {"UInt", 4}}, {"int64_t", {"Long", 8}}, {"uint64_t", {"ULong", 8}},
    {"size_t", {"USize", 8}}, {"uintptr_t", {"USize", 8}}, {"ptrdiff_t", {"ISize", 8}}, {"intptr_t", {"ISize", 8}}
};

std::string unqualified(const std::string& c) {
    std::vector<std::string> tokens;
    for (const auto& word : split(c, " ")) {
        if (word != "const" && word != "restrict" && word != "volatile" && word != "_Nonnull" && word != "_Nullable" && !word.empty())
            tokens.push_back(word);
    }
    return join(tokens, " ");
}

std::string tagName(const std::string& type) {
    for (const char* prefix : {"struct ", "union ", "enum "}) if (startsWith(type, prefix)) return removePrefix(type, prefix);
    return type;
}

bool inHeader(const Node& decl) {
    const Node& loc = decl["loc"];
    const Node& at = loc.properties.contains("expansionLoc") ? loc["expansionLoc"] : loc;
    return at.properties.contains("offset") && !at.properties.contains("includedFrom") && decl.get("isImplicit") != "true";
}

size_t aligned(size_t width, size_t alignment) {
    return (width + alignment - 1) / alignment * alignment;
}

struct Generator {
    const Options& o;
    std::map<std::string, const Node*> records, enums, aliases;
    std::map<std::string, std::string> tagNames;
    std::map<std::string, Type> resolved;
    std::set<std::string> active, selected, declared, functions;
    std::string types, constants, signatures, checks, adapters;

    std::string declare(const std::string& key) {
        std::string name = o.name(key);
        if (!declared.insert(name).second) reject("duplicate Azora name '" + name + "', use --rename");
        return name;
    }

    bool wanted(const std::string& name) {
        if (o.only.empty()) return true;
        if (!o.only.count(name)) return false;
        selected.insert(name);
        return true;
    }

    Type type(const std::string& spelling, const std::string& where, bool input = false) {
        std::string c = unqualified(spelling);
        if (c.find("va_list") != std::string::npos) reject(where + ": va_list is unsupported");
        if (auto scalar = scalars.find(c); scalar != scalars.end()) return scalar->second;
        if (auto at = c.find("(*)("); at != std::string::npos && endsWith(c, ")")) {
            Type result = type(trim(c.substr(0, at)), where);
            std::string args = c.substr(at + 4, c.size() - at - 5);
            if (args.empty() || contains(args, "...") || result.record || result.callback)
                reject(where + ": unsupported C callback '" + c + "'");
            std::vector<std::string> params;
            if (args != "void") for (const auto& a : split(args, ",")) {
                Type param = type(trim(a), where);
                if (param.record || param.callback) reject(where + ": aggregate or nested callback parameter");
                params.push_back(param.az);
            }
            return {"(" + join(params, ", ") + ") -> " + result.az, 8, false, true};
        }
        if (endsWith(c, "*")) {
            std::string base = trim(removeSuffix(c, "*"));
            if (input && base == "char" && startsWith(spelling, "const ")) return {"String", 8};
            if (base == "void") return {"Byte^", 8, false, false, true};
            // A C pointer to a record addresses the bytes themselves. T^ in
            // Azora would instead point at a slot holding a pack address.
            if (records.count(tagName(base))) {
                if (records.at(tagName(base))->get("completeDefinition") != "true") return {type(base, where).az + "^", 8, false, false, true};
                return {"Byte^", 8, false, false, true};
            }
            if (startsWith(base, "struct ") || startsWith(base, "union ")) return {"Byte^", 8, false, false, true};
            Type element = type(base, where);
            if (element.callback || element.record) return {"Byte^", 8, false, false, true};
            return {element.az + "^", 8, false, false, true};
        }
        std::string key = tagName(c);
        if (auto known = resolved.find(key); known != resolved.end()) return known->second;
        if (!active.insert(key).second) reject(where + ": recursive C type '" + key + "'");
        Type t{"", 0};
        if (records.count(key)) t = record(key, *records.at(key));
        else if (enums.count(key)) t = enumeration(key, *enums.at(key));
        else if (aliases.count(key)) {
            const auto& alias = *aliases.at(key);
            t = type(alias.type(), where);
            if (inHeader(alias)) {
                std::string name = declare(key);
                types += "typealias " + name + " = " + t.az + "\n";
                t.az = name;
            }
        } else reject(where + ": unsupported C type '" + spelling + "'");
        active.erase(key);
        resolved.emplace(key, t);
        return t;
    }

    Type enumeration(const std::string& key, const Node& e) {
        std::string name = key.empty() ? "Int" : declare(key);
        std::string c = e.get("name").empty() ? key : "enum " + key;
        if (!key.empty()) checks += "_Static_assert(sizeof(" + c + ") == 4, \"" + key + " enum width\");\n";
        // Keep the numeric C values, including aliases and gaps.
        if (!key.empty()) types += "typealias " + name + " = Int\n";
        int64_t value = 0;
        for (const auto& entry : e.children()) {
            if (entry.get("kind") != "EnumConstantDecl") continue;
            const Node* init = &entry;
            while (!init->children().empty() && init->get("value").empty()) init = &init->children().front();
            if (!init->get("value").empty()) {
                const auto& number = init->get("value");
                auto parsed = std::from_chars(number.data(), number.data() + number.size(), value);
                if (parsed.ec != std::errc{}) reject(key + ": invalid enum value");
            }
            if (value < INT32_MIN || value > INT32_MAX) reject(key + ": enum value outside signed 32-bit range");
            constants += "fin " + declare(entry.get("name")) + ": " + name + " = " + std::to_string(value++) + "\n";
        }
        return {name, 4};
    }

    Type record(const std::string& key, const Node& r) {
        std::string name = declare(key);
        if (r.get("completeDefinition") != "true") {
            types += "typealias " + name + " = Byte // opaque, use through a pointer\n";
            return {name, 0, true};
        }
        bool isUnion = r.get("tagUsed") == "union";
        std::string c = r.get("name").empty() ? key : r.get("tagUsed") + " " + key;
        std::string definition = (isUnion ? "unsafe union " : "pack ") + name + " {\n";
        size_t width = 0, alignment = 1;
        std::set<std::string> fields;
        for (const auto& field : r.children()) {
            if (field.get("kind") != "FieldDecl") continue;
            std::string member = field.get("name");
            if (member.empty()) reject(key + ": anonymous member is unsupported");
            std::string path = key + "." + member;
            if (field.get("isBitfield") == "true") reject(path + ": bitfield is unsupported");
            Type t = type(field.type(), path);
            if (!t.bytes || t.record) reject(path + ": inline record fields require a C adapter");
            // An address inside a C record is not an Azora-owned block.
            if (t.callback || t.address) t.az = "USize";
            std::string mapped = o.name(member, key);
            if (!fields.insert(mapped).second) reject(path + ": duplicate field '" + mapped + "'");
            size_t offset = isUnion ? 0 : aligned(width, t.bytes);
            width = std::max(width, offset + t.bytes);
            alignment = std::max(alignment, t.bytes);
            definition += std::string(isUnion ? "    " : "    var ") + mapped + ": " + t.az + "\n";
            checks += "_Static_assert(offsetof(" + c + ", " + member + ") == " + std::to_string(offset) + ", \"" + path + " offset\");\n";
            checks += "_Static_assert(sizeof(((" + c + "*)0)->" + member + ") == " + std::to_string(t.bytes) + ", \"" + path + " size\");\n";
        }
        if (width == 0) reject(key + ": empty record is unsupported");
        width = aligned(width, alignment);
        checks += "_Static_assert(sizeof(" + c + ") == " + std::to_string(width) + ", \"" + key + " size\");\n";
        checks += "_Static_assert(_Alignof(" + c + ") == " + std::to_string(alignment) + ", \"" + key + " alignment\");\n";
        types += definition + "}\n";
        return {name, width, true};
    }

    void function(const Node& f) {
        std::string symbol = f.get("name");
        if (!functions.insert(symbol).second) return;
        if (f.get("variadic") == "true") reject(symbol + ": variadic functions are unsupported");
        std::string ret = trim(substringBefore(f.type(), "("));
        Type result = type(ret, symbol);
        if (result.callback) reject(symbol + ": returning a function pointer is unsupported");
        std::vector<std::string> params, inputs, args;
        std::set<std::string> used;
        bool callback = false;
        bool shim = result.record || f.get("storageClass") == "static" || f.get("inline") == "true";
        for (const auto& arg : f.children()) {
            if (arg.get("kind") != "ParmVarDecl") continue;
            std::string local = "arg" + std::to_string(params.size());
            std::string param = arg.get("name").empty() ? local : o.name(arg.get("name"), symbol);
            if (!used.insert(param).second) reject(symbol + ": duplicate parameter '" + param + "'");
            std::string c = arg.type();
            Type t = type(c, symbol + "." + param, true);
            shim = shim || t.record;
            callback = callback || t.callback;
            params.push_back(param + ": " + t.az + (t.record ? "^" : ""));
            if (t.record) {
                // alloc^ Pack(...) holds a pointer to a pack pointer. Give
                // the C compiler an actual value and let it choose the ABI.
                inputs.push_back(c + " **" + local);
                args.push_back("**" + local);
            } else {
                if (auto pos = c.find("(*)"); pos != std::string::npos) {
                    c.insert(pos + 2, local);
                    inputs.push_back(c);
                } else inputs.push_back(c + " " + local);
                args.push_back(local);
            }
        }
        if (result.record) {
            std::string dest = "destination";
            while (used.count(dest)) dest += "_";
            params.push_back(dest + ": " + result.az + "^");
            inputs.push_back(ret + " **dest");
        }
        std::string target = symbol;
        std::string name = declare(symbol);
        // A renamed bridge normally forwards through an Azora function. A C
        // callback must see the direct lambda, so forward inside C instead.
        if (callback && shim && name == symbol) reject(symbol + ": choose a different --rename for the callback adapter");
        if (shim || (callback && name != symbol)) {
            target = callback ? name : "azora_" + replaceAll(o.module, ".", "_") + "_" + symbol;
            std::string body = result.record ? "**dest = " : ret == "void" ? "" : "return ";
            adapters += (result.record ? "void" : ret) + " " + target + "(" + (inputs.empty() ? "void" : join(inputs, ", ")) + ") {\n    " +
                        body + symbol + "(" + join(args, ", ") + ");\n}\n";
        }
        signatures += "    // " + symbol + ": " + f.type() + "\n";
        signatures += "    func " + (name == target ? "" : "\"" + target + "\" ") + name + "(" + join(params, ", ") + ")";
        if (!result.record && ret != "void") signatures += ": " + result.az;
        signatures += "\n";
    }

    std::string generate(const Node& ast) {
        for (const auto& decl : ast.children()) {
            if (decl.get("kind") != "TypedefDecl") continue;
            aliases[decl.get("name")] = &decl;
            for (const auto& child : decl.children()) {
                const auto& tag = child["ownedTagDecl"];
                if (!tag.get("id").empty() && tag.get("name").empty() && !contains(decl.type(), "*"))
                    tagNames[tag.get("id")] = decl.get("name");
            }
        }
        auto nameOf = [&](const Node& d) {
            if (tagNames.count(d.get("id"))) return tagNames.at(d.get("id"));
            return d.get("name");
        };
        for (const auto& d : ast.children()) {
            std::string name = nameOf(d);
            if (name.empty()) continue;
            if (d.get("kind") == "RecordDecl" && (!records.count(name) || d.get("completeDefinition") == "true")) records[name] = &d;
            if (d.get("kind") == "EnumDecl") enums[name] = &d;
        }
        for (const auto& d : ast.children()) {
            if (!inHeader(d)) continue;
            std::string name = nameOf(d);
            if (!wanted(name)) continue;
            const auto& kind = d.get("kind");
            if (kind == "FunctionDecl") function(d);
            if (kind == "VarDecl" && !o.only.empty()) reject(name + ": C global variables are unsupported");
            if (kind == "RecordDecl" || kind == "EnumDecl" || kind == "TypedefDecl") {
                if (name.empty() && kind == "EnumDecl") {
                    enumeration("", d);
                    continue;
                }
                if (name.empty()) reject("anonymous " + d.get("tagUsed") + " without a typedef");
                type(name, name);
            }
        }
        for (const auto& [key, value] : macros(o)) {
            if (!wanted(key)) continue;
            bool wide = false;
            if (value.front() != '"') {
                int32_t n;
                wide = std::from_chars(value.data(), value.data() + value.size(), n).ec == std::errc::result_out_of_range;
            }
            constants += "fin " + declare(key) + (wide ? ": Long = " : " = ") + value + "\n";
        }
        for (const auto& key : o.only) if (!selected.count(key)) reject("declaration not found: " + key);
        std::string az = "module " + o.module + "\n";
        if (!types.empty()) az += "\n" + types;
        if (!constants.empty()) az += "\n" + constants;
        if (!signatures.empty()) az += "\nbridge .C {\n" + signatures + "}\n";
        return az;
    }
};

struct Temporary {
    std::string path;
    ~Temporary() { removeAll(path); }
};

}  // namespace

int bindgen(const std::vector<std::string>& arguments) {
    if (arguments.empty() || arguments.front() == "--help") {
        std::fputs(help, stdout);
        return arguments.empty() ? 2 : 0;
    }
    Options options = parse(arguments);
    std::string json = clangOutput(options, options.header, {"-fsyntax-only", "-Xclang", "-ast-dump=json"});
    Node ast = AstReader{json}.read();
    Generator generator{options};
    std::string az = generator.generate(ast);
    if (!generator.adapters.empty() && options.shim.empty()) reject("C adapters required, provide -o module.az or --shim file.c");
    if (!generator.checks.empty() || !generator.adapters.empty()) {
        auto dir = createTemporaryDirectory("azora-bindgen");
        if (!dir) reject("cannot create temporary directory");
        Temporary temporary{*dir};
        std::string header = substringAfterLast(options.header, "/");
        if (header.find_first_of("\"\n\r") != std::string::npos) reject("invalid header path");
        std::string c = "#include \"" + header + "\"\n#include <stddef.h>\n\n" + generator.checks + "\n" + generator.adapters;
        std::string probe = temporary.path + "/layout.c";
        writeFile(probe, c);
        options.flags.insert(options.flags.begin(), "-I" + substringBeforeLast(absolutePath(options.header), "/"));
        clangOutput(options, probe, {"-fsyntax-only"});
        if (!options.shim.empty()) writeFile(options.shim, c);
    }
    if (options.output.empty()) std::fputs(az.c_str(), stdout);
    else writeFile(options.output, az);
    return 0;
}
}  // namespace azora
