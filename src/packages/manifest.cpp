// See manifest.h.
#include "packages/manifest.h"

#include "base/chars.h"
#include "base/text.h"

#include <algorithm>

namespace azora {

namespace {

/** The start of the line that holds position [at]: past the last line break at or before `at - 1`. */
size_t lineStart(const std::u16string& text, int32_t at) {
    if (at <= 0) return 0;
    size_t newline = text.rfind(u'\n', (size_t)at - 1);
    return newline == std::u16string::npos ? 0 : newline + 1;
}

bool isBlankBetween(const std::u16string& text, size_t from, size_t to) {
    return std::all_of(text.begin() + (std::ptrdiff_t)from, text.begin() + (std::ptrdiff_t)to, isWhitespace);
}

std::u16string indentation(const std::u16string& text, int32_t at) {
    size_t start = lineStart(text, at);
    size_t end = start;
    while (end < (size_t)at && (text[end] == u' ' || text[end] == u'\t')) end++;
    return text.substr(start, end - start);
}

std::vector<std::string> strings(const AzonValue* value) {
    std::vector<std::string> out;
    if (!value || value->kind != AzonValue::Kind::Arr) return out;
    for (const AzonValue& element : value->elements) {
        if (std::optional<std::string> text = element.text()) out.push_back(*text);
    }
    return out;
}

}  // namespace

std::string Manifest::Dependency::reference() const {
    if (rev) return "rev:" + *rev;
    if (tag) return "tag:" + *tag;
    if (branch) return "branch:" + *branch;
    return "default";
}

std::string Manifest::Dependency::render() const {
    std::string out = "{ ";
    auto field = [&](const char* key, const std::optional<std::string>& value) {
        if (value) out += std::string(key) + ": " + Azon::quote(*value) + " ";
    };
    field("path", path);
    field("git", git);
    field("rev", rev);
    field("tag", tag);
    field("branch", branch);
    return out + "}";
}

std::string Manifest::withDependency(const Dependency& dependency) const {
    std::string edited = withoutDependency(dependency.name);
    Manifest reread = parse(dir, file, edited);
    std::u16string text = units(edited);
    std::u16string member = units(Azon::key(dependency.name) + ": " + dependency.render());
    if (const AzonValue* block = objectAt(reread.document, "dependencies")) {
        std::u16string indent = block->members.empty() ? u"    " : indentation(text, block->members.front().start);
        size_t close = (size_t)block->end - 1;
        size_t start = lineStart(text, (int32_t)close);
        // Before the closing brace's own line when it stands alone, else just before it.
        if (isBlankBetween(text, start, close)) return encodeUtf8(text.substr(0, start) + indent + member + u"\n" + text.substr(start));
        return encodeUtf8(text.substr(0, close) + u" " + member + u" " + text.substr(close));
    }
    std::u16string addition = u"dependencies: {\n    " + member + u"\n}\n";
    // An explicit `{ … }` document takes the member inside its braces.
    if (startsWith(trimStart(edited), "{")) {
        size_t close = (size_t)reread.document.end - 1;
        return encodeUtf8(text.substr(0, close) + u"\n" + addition + text.substr(close));
    }
    std::string body = trimEnd(edited);
    return (body.empty() ? "" : body + "\n\n") + encodeUtf8(addition);
}

std::string Manifest::withoutDependency(const std::string& name) const {
    const AzonValue* block = objectAt(document, "dependencies");
    const AzonMember* member = block ? block->member(name) : nullptr;
    if (!member) return source;
    std::u16string text = units(source);
    size_t from = (size_t)member->start;
    size_t to = (size_t)member->value.end;
    size_t start = lineStart(text, member->start);
    size_t lineEnd = std::min(text.find(u'\n', to), text.size());
    // A member alone on its lines takes those lines with it.
    std::string rest = trim(encodeUtf8(text.substr(to, lineEnd - to)));
    bool onlyCommas = std::all_of(rest.begin(), rest.end(), [](char c) { return c == ','; });
    if (isBlankBetween(text, start, from) && onlyCommas) {
        from = start;
        to = lineEnd < text.size() ? lineEnd + 1 : lineEnd;
    } else if (to < text.size() && text[to] == u',') {
        to++;
    }
    return encodeUtf8(text.substr(0, from) + text.substr(to));
}

Manifest Manifest::parse(const std::string& dir, const std::string& file, const std::string& source) {
    Manifest manifest;
    manifest.dir = dir;
    manifest.file = file;
    manifest.source = source;
    try {
        manifest.document = Azon::parse(source);
    } catch (const AzonError& error) {
        throw PackageError{file + ": " + error.message};
    }
    const AzonValue& doc = manifest.document;
    bool workspace = doc.get("workspace") != nullptr || doc.get("members") != nullptr;
    auto unit = [&](const std::string& key) -> std::optional<Identity> {
        const AzonValue* object = objectAt(doc, key);
        if (!object) return std::nullopt;
        // A workspace's nameless `package:` is metadata its members inherit
        // (authors, license), not a package of its own.
        if (workspace && !object->get("name")) return std::nullopt;
        std::optional<std::string> name = textAt(*object, "name");
        if (!name) throw PackageError{file + ": '" + key + "' has no name"};
        std::string version = "0.0.0";
        if (const AzonValue* written = object->get("version")) {
            if (written->kind == AzonValue::Kind::Str || written->kind == AzonValue::Kind::Num) version = written->content;
        }
        return Identity{*name, version, textAt(*object, "module"), textAt(*object, "entry").value_or("main.az"),
                        textAt(*object, "src").value_or("src")};
    };
    if (const AzonValue* block = objectAt(doc, "dependencies")) {
        for (const AzonMember& member : block->members) {
            if (!member.value.isObject()) {
                throw PackageError{file + ": dependency '" + member.key + "' must be an object such as { path: \"…\" }"};
            }
            Dependency dependency{member.key,
                                  textAt(member.value, "path"),
                                  textAt(member.value, "git"),
                                  textAt(member.value, "rev"),
                                  textAt(member.value, "tag"),
                                  textAt(member.value, "branch")};
            if (dependency.path.has_value() == dependency.git.has_value()) {
                throw PackageError{file + ": dependency '" + member.key + "' needs exactly one of 'path' and 'git'"};
            }
            if (dependency.references() > 1) {
                throw PackageError{file + ": dependency '" + member.key + "' names more than one of 'rev', 'tag' and 'branch'"};
            }
            manifest.dependencies.push_back(dependency);
        }
    }
    if (const AzonValue* native = objectAt(doc, "native")) {
        manifest.native = Native{strings(native->get("frameworks")), strings(native->get("libs")), strings(native->get("sources"))};
    }
    if (const auto* features = doc.get("features")) {
        if (!features->isObject()) throw PackageError{file + ": 'features' must be an object"};
        for (const auto& [key, value, start] : features->members) {
            if (key.empty() || key.front() < 'a' || key.front() > 'z' ||
                key.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") != std::string::npos) {
                throw PackageError{file + ": invalid feature name '" + key + "'"};
            }
            if (value.kind != AzonValue::Kind::Bool) throw PackageError{file + ": feature '" + key + "' needs a boolean default"};
            manifest.features.set(key, value.truth);
        }
    }
    manifest.profiles.set("debug", Profile{false});
    manifest.profiles.set("release", Profile{true});
    if (const auto* profiles = doc.get("profiles")) {
        if (!profiles->isObject()) throw PackageError{file + ": 'profiles' must be an object"};
        for (const auto& [key, value, start] : profiles->members) {
            std::string where = file + ": profile '" + key + "'";
            if (key.empty() || key == "debug" || key == "release") throw PackageError{where + " needs a distinct name"};
            const auto* release = value.get("release");
            if (!release || release->kind != AzonValue::Kind::Bool) throw PackageError{where + " needs a boolean 'release'"};
            Profile profile{release->truth};
            if (const auto* list = value.get("features")) {
                if (list->kind != AzonValue::Kind::Arr) throw PackageError{where + " needs an array of features"};
                for (const auto& item : list->elements) {
                    if (!item.text() || !manifest.features.contains(item.content)) {
                        throw PackageError{where + " names an unknown feature '" + item.content + "'"};
                    }
                    profile.features.push_back(item.content);
                }
            }
            manifest.profiles.set(key, std::move(profile));
        }
    }
    manifest.members = strings(doc.get("members"));
    if (manifest.members.empty()) {
        if (const AzonValue* declared = objectAt(doc, "workspace")) manifest.members = strings(declared->get("members"));
    }
    manifest.project = unit("project");
    manifest.pkg = unit("package");
    if (manifest.project && manifest.pkg) throw PackageError{file + ": declares both 'project' and 'package'"};
    return manifest;
}

}  // namespace azora
