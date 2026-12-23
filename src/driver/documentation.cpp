#include "driver/source_tools.h"

#include "base/failure.h"
#include "base/fs.h"
#include "base/text.h"
#include "driver/run_commands.h"

#include <cstdio>
#include <set>

namespace azora::source {
namespace {

using T = TokenType;

bool container(const std::string& word) {
    return word == "pack" || word == "spec" || word == "impl" || word == "enum" || word == "error" ||
           word == "union" || word == "annot";
}

bool declaration(const std::string& word) {
    return container(word) || word == "module" || word == "func" || word == "prop" || word == "oper" ||
           word == "fin" || word == "var" || word == "let" || word == "typealias" || word == "macro" ||
           word == "ctor" || word == "dtor" || word == "assoc";
}

std::string markdown(const std::string& comment) {
    std::string body;
    bool example = false;
    for (auto line : split(comment.substr(3, comment.size() - 5), "\n")) {
        line = trimStart(line);
        if (startsWith(line, "*")) line.erase(0, 1);
        if (startsWith(line, " ")) line.erase(0, 1);
        line = trimEnd(line);
        if (startsWith(line, "```")) example = !example;
        if (!example && startsWith(line, "@file ")) continue;
        if (!example && (startsWith(line, "@param ") || startsWith(line, "@generic "))) {
            bool generic = startsWith(line, "@generic ");
            auto value = trimStart(line.substr(generic ? 9 : 7));
            size_t end = value.find_first_of(" \t");
            line = std::string(generic ? "- **Type parameter** " : "- **Parameter** ") + "`" + value.substr(0, end) + "`";
            if (end != std::string::npos) line += " " + trimStart(value.substr(end));
        } else if (!example && startsWith(line, "@return ")) {
            line = "- **Returns** " + line.substr(8);
        }
        body += line + "\n";
    }
    return trim(body);
}

struct Header {
    std::string text;
    std::string kind;
    int32_t line = 0;
};

// Retain the source signature, including default arguments and annotations.
// Stop at the body or initializer. The enclosing scan owns brace matching.
Header signature(const std::vector<Piece>& pieces, size_t i) {
    Header header;
    int depth = 0;
    bool gap = false;
    for (; i < pieces.size(); i++) {
        const Piece& p = pieces[i];
        if (p.comment()) {
            if (startsWith(p.text, "/**")) break;
            gap = true;
            continue;
        }
        if (p.newline()) {
            if (depth == 0 && !header.kind.empty()) {
                if (i == 0 || pieces[i - 1].type != T::COLON) break;
                gap = true;
                continue;
            }
            if (depth == 0 && !header.text.empty()) header.text += "\n";
            gap = depth > 0;
            continue;
        }
        if (!depth) {
            if (p.type == T::L_BRACE || p.type == T::R_BRACE || p.type == T::SEMICOLON || p.type == T::TEST ||
                p.type == T::IMPORT || (p.type == T::EQUAL && header.kind != "typealias" && header.kind != "oper")) break;
            if (header.kind.empty() && declaration(p.text)) {
                header.kind = p.text;
                header.line = p.line;
            }
        }
        if (p.type == T::L_PAREN || p.type == T::L_BRACKET) depth++;
        if (p.type == T::R_PAREN || p.type == T::R_BRACKET) depth--;
        if (depth < 0) break;
        if ((gap || p.spaced) && !header.text.empty() && header.text.back() != '\n') header.text += ' ';
        header.text += p.text;
        gap = false;
    }
    return header;
}

// Check only declared names and explicit return types. No imports or macro
// evaluation are needed, so this also works on a single library source.
void validateTags(const Header& header, const Piece& comment) {
    auto tokens = scan(header.text);
    std::set<std::string> parameters, generics, seen;
    bool returns = false;
    size_t i = 0;
    while (i < tokens.size() && tokens[i].text != header.kind) i++;
    if (i == tokens.size()) return;
    i++;
    if (container(header.kind) && i < tokens.size() && tokens[i].type != T::LESS) i++;
    if (i < tokens.size() && tokens[i].type == T::LESS) {
        int depth = 1;
        bool name = true;
        for (i++; i < tokens.size() && depth; i++) {
            const Piece& p = tokens[i];
            if (p.type == T::LESS) depth++;
            else if (closingLevels(p.type)) depth -= closingLevels(p.type);
            else if (depth == 1 && p.type == T::COMMA) name = true;
            else if (depth == 1 && name && p.type == T::IDENTIFIER) {
                generics.insert(p.text);
                name = false;
            }
        }
        // The loop stops at the first piece following the generic header.
    }
    bool callable = header.kind == "func" || header.kind == "ctor" || header.kind == "oper" || header.kind == "prop";
    if (callable) {
        int depth = 0;
        bool args = false;
        for (; i < tokens.size(); i++) {
            const auto& p = tokens[i];
            if (p.type == T::L_PAREN) { depth++; args = true; }
            else if (p.type == T::R_PAREN) depth--;
            else if (p.type == T::COLON && depth == 1 && i && tokens[i - 1].type == T::IDENTIFIER)
                parameters.insert(tokens[i - 1].text);
            else if (p.type == T::COLON && depth == 0 && (args || header.kind == "prop") && i + 1 < tokens.size()) {
                returns = tokens[i + 1].text != "Unit" && tokens[i + 1].text != "Nothing";
                break;
            }
        }
    }
    int32_t number = comment.line - 1;
    bool example = false;
    for (auto line : split(comment.text.substr(3, comment.text.size() - 5), "\n")) {
        number++;
        line = trim(line);
        if (startsWith(line, "*")) line = trimStart(line.substr(1));
        if (startsWith(line, "```")) example = !example;
        if (example || !startsWith(line, "@")) continue;
        auto tag = line.substr(0, line.find_first_of(" \t"));
        if (tag != "@param" && tag != "@generic" && tag != "@return") continue;
        auto value = trimStart(line.substr(tag.size()));
        std::string name = tag == "@return" ? "" : value.substr(0, value.find_first_of(" \t"));
        std::string key = tag + (name.empty() ? "" : " " + name);
        auto error = [&](const std::string& what) { fail("line " + str(number) + ": " + key + " " + what); };
        if (!seen.insert(key).second) error("appears twice");
        if (tag == "@param" && !parameters.contains(name)) error("does not name a parameter");
        if (tag == "@generic" && !generics.contains(name)) error("does not name a type parameter");
        if (tag == "@return" && !returns) error("requires a declared result");
    }
}

}  // namespace

std::string hoverDocumentation(const std::string& text, int32_t line) {
    auto pieces = scan(text);
    for (size_t i = 0; i < pieces.size() && pieces[i].line <= line; i++) {
        const Piece& p = pieces[i];
        if (p.comment() && startsWith(p.text, "/**") && p.text.size() > 5 &&
            signature(pieces, i + 1).line == line) return markdown(p.text);
    }
    return "";
}

std::string documentation(const std::string& path, const std::string& text, bool validate) {
    auto pieces = scan(text);
    std::string out;
    // Only type and implementation bodies expose members. Local comments in
    // function bodies and test fixtures are not part of the module reference.
    std::vector<std::string> scopes;
    std::string owner;
    for (size_t i = 0; i < pieces.size(); i++) {
        const auto& p = pieces[i];
        bool visible = scopes.empty() || !scopes.back().empty();
        if (p.type == T::L_BRACE) {
            scopes.push_back(visible ? owner : "");
            owner.clear();
        } else if (p.type == T::R_BRACE) {
            if (!scopes.empty()) scopes.pop_back();
            owner.clear();
        } else if (visible && container(p.text)) {
            owner = signature(pieces, i).text;
        } else if (visible && p.comment() && startsWith(p.text, "/**") && p.text.size() > 5) {
            auto body = markdown(p.text);
            if (body.empty()) continue;
            auto header = signature(pieces, i + 1);
            if (header.kind.empty()) continue;
            if (validate) validateTags(header, p);
            size_t lastLine = header.text.rfind('\n');
            std::string title = lastLine == std::string::npos ? header.text : header.text.substr(lastLine + 1);
            size_t end = title.find_first_of("(:");
            if (end != std::string::npos && header.kind != "oper") title = trimEnd(title.substr(0, end));
            if (!scopes.empty()) title = scopes.back() + " / " + title;
            out += "### `" + title + "`\n\n```azora\n" + header.text + "\n```\n\n" + body +
                   "\n\nSource line " + str(header.line) + "\n\n";
        }
    }
    return out.empty() ? "" : "## `" + path + "`\n\n" + out;
}

int docCommand(const std::vector<std::string>& args) {
    std::string target, output;
    bool check = false, validate = false;
    auto usage = []() {
        std::fputs("Usage: azora doc <file.az | dir> [--validate] [-o reference.md [--check]]\n", stderr);
        return ExitStatus::USAGE;
    };
    for (size_t i = 0; i < args.size(); i++) {
        if (args[i] == "--check") check = true;
        else if (args[i] == "--validate") validate = true;
        else if (args[i] == "-o" && i + 1 < args.size() && output.empty()) output = args[++i];
        else if (target.empty() && !startsWith(args[i], "-")) target = args[i];
        else return usage();
    }
    if (target.empty() || (check && output.empty()) || (!output.empty() && !endsWith(output, ".md"))) return usage();
    std::string result = "# Azora API\n\n";
    for (const auto& file : files(target)) {
        try {
            result += documentation(file, read(file), validate);
        } catch (const CompileFailure& error) {
            fail(file + ": " + error.message);
        }
    }
    result = trimEnd(result) + "\n";
    if (output.empty()) std::fwrite(result.data(), 1, result.size(), stdout);
    else if (check) {
        if (readFile(output) != result) {
            std::fprintf(stderr, "Documentation is missing or outdated: %s\n", output.c_str());
            return 1;
        }
    } else {
        if (entryKind(output) == "Symlink") fail("Refusing to overwrite a symlink: " + output);
        writeFile(output, result);
    }
    return 0;
}

}  // namespace azora::source
