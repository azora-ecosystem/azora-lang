// Package interfaces and the builds on them (see package_interface.h).
#include "driver/package_interface.h"

#include "base/failure.h"
#include "base/numbers.h"
#include "base/sha256.h"
#include "base/text.h"
#include "driver/compiler.h"
#include "frontend/lexer.h"
#include "frontend/parser.h"
#include "frontend/test_scopes.h"
#include "ir/mangling.h"
#include "ir/value_copies.h"
#include "stdlib/az_stdlib.h"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace azora {

namespace {

bool lessUtf16(const std::string& a, const std::string& b) { return compareUtf16(a, b) < 0; }

std::vector<std::string> sortedNames(std::vector<std::string> names) {
    std::stable_sort(names.begin(), names.end(), lessUtf16);
    return names;
}

std::vector<std::string> sortedNames(const OrderedSet<std::string>& names) { return sortedNames(names.items); }

/** [map]'s entries in key order. */
template <class V>
std::vector<std::pair<std::string, V>> sortedByKey(const OrderedMap<std::string, V>& map) {
    std::vector<std::pair<std::string, V>> entries(map.entries.begin(), map.entries.end());
    std::stable_sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) { return lessUtf16(a.first, b.first); });
    return entries;
}

/** `[(a, b), (c, d)]`: sorted entries as a list of pairs prints. */
std::string pairsText(const OrderedMap<std::string, std::string>& map) {
    std::string out = "[";
    bool first = true;
    for (const auto& [key, value] : sortedByKey(map)) {
        if (!first) out += ", ";
        first = false;
        out += "(" + key + ", " + value + ")";
    }
    return out + "]";
}

std::string joinInts(const OrderedSet<int32_t>& values) {
    std::vector<int32_t> sorted = values.items;
    std::sort(sorted.begin(), sorted.end());
    std::string out;
    for (size_t i = 0; i < sorted.size(); i++) {
        if (i > 0) out += ",";
        out += str(sorted[i]);
    }
    return out;
}

std::string joinSorted(const OrderedSet<std::string>& values, const char* separator) {
    std::string out;
    bool first = true;
    for (const std::string& value : sortedNames(values)) {
        if (!first) out += separator;
        first = false;
        out += value;
    }
    return out;
}

/** The non-empty words of [set], sorted and space-separated. */
std::string words(const OrderedSet<std::string>& set) {
    OrderedSet<std::string> kept;
    for (const std::string& word : set) {
        if (!word.empty()) kept.add(word);
    }
    return joinSorted(kept, " ");
}

OrderedSet<std::string> wordSet(const std::string& text) {
    OrderedSet<std::string> out;
    for (const std::string& word : split(text, " ")) {
        if (!word.empty()) out.add(word);
    }
    return out;
}

OrderedSet<int32_t> ints(const std::string& text) {
    OrderedSet<int32_t> out;
    for (const std::string& item : split(text, ",")) {
        if (!item.empty()) out.add(parseIntStrict(item, 10));
    }
    return out;
}

std::string escape(const std::string& text) {
    std::string out;
    for (char c : text) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '\t': out += "\\t"; break;
            case '\n': out += "\\n"; break;
            default: out.push_back(c);
        }
    }
    return out;
}

std::string unescape(const std::string& text) {
    if (text.find('\\') == std::string::npos) return text;
    std::string out;
    size_t i = 0;
    while (i < text.size()) {
        char c = text[i];
        if (c == '\\' && i + 1 < text.size()) {
            char next = text[i + 1];
            out.push_back(next == 't' ? '\t' : next == 'n' ? '\n' : next);
            i += 2;
        } else {
            out.push_back(c);
            i++;
        }
    }
    return out;
}

/** `module::name` as its two halves, or none when it is not one. */
std::optional<std::pair<std::string, std::string>> identity(const std::string& text) {
    size_t at = text.find("::");
    if (at == std::string::npos || at == 0) return std::nullopt;
    return std::make_pair(text.substr(0, at), text.substr(at + 2));
}

std::string moduleOfIdentity(const std::string& identity) {
    size_t at = identity.find("::");
    return at == std::string::npos ? identity : identity.substr(0, at);
}

bool isWordStart(char c) { return c == '_' || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }
bool isWordPart(char c) { return isWordStart(c) || (c >= '0' && c <= '9'); }

/** Every identifier-shaped word of [text], into [into]. */
void identifiers(const std::string& text, std::unordered_set<std::string>& into) {
    size_t at = 0;
    while (at < text.size()) {
        char c = text[at];
        if (isWordStart(c)) {
            size_t start = at;
            while (at < text.size() && isWordPart(text[at])) at++;
            into.insert(text.substr(start, at - start));
        } else if (c >= '0' && c <= '9') {
            while (at < text.size() && isWordPart(text[at])) at++;
        } else {
            at++;
        }
    }
}

/** [text] without what says where a node was written (`line=N, `, `column=N`, `length=N`): its meaning only. */
std::string withoutPositions(const std::string& text) {
    std::string out;
    size_t i = 0;
    while (i < text.size()) {
        bool removed = false;
        for (const char* label : {"line=", "column=", "length="}) {
            size_t length = std::char_traits<char>::length(label);
            if (text.compare(i, length, label) != 0) continue;
            size_t end = i + length;
            size_t digits = end;
            while (digits < text.size() && text[digits] >= '0' && text[digits] <= '9') digits++;
            if (digits == end) continue;
            end = digits;
            if (end < text.size() && text[end] == ',') end++;
            if (end < text.size() && text[end] == ' ') end++;
            i = end;
            removed = true;
            break;
        }
        if (!removed) out.push_back(text[i++]);
    }
    return out;
}

/** A record's text form (see Dumper::recordText). */
template <class T>
std::string recordText(const T& value) {
    Dumper d;
    d.recordText = true;
    dumpValue(d, value, 0);
    return std::move(d.out);
}

void importLeaves(const ImportSpec& spec, std::vector<const ImportSpec*>& out) {
    if (spec.selector.kind == SelectorKind::Group) {
        for (const ImportSpec& member : spec.selector.members) importLeaves(member, out);
    } else {
        out.push_back(&spec);
    }
}

/** UTF-16 units of [text] up to [count]. */
std::string takeUtf16(const std::string& text, size_t count) {
    std::u16string units = decodeWtf8(text);
    if (units.size() <= count) return text;
    return encodeUtf8(std::u16string_view(units).substr(0, count));
}

bool endsWithNumber(const std::string& name) {
    size_t dot = name.rfind('.');
    if (dot == std::string::npos || dot + 1 >= name.size()) return false;
    for (size_t i = dot + 1; i < name.size(); i++) {
        if (name[i] < '0' || name[i] > '9') return false;
    }
    return true;
}

/** The parsed program [entry] names, or none when it does not parse. */
std::optional<Program> parsed(Arena& arena, const std::string& entry) {
    try {
        AzStdlib::loadPrograms();
        TypeListEnv lists = AzStdlib::comptimeLists();
        EnumEnv enums = AzStdlib::declaredEnums();
        TypeListScopes scopes = AzStdlib::comptimeListScopes();
        Parser parser(arena, Lexer(entry).tokenize(), &lists, &enums, false, &scopes);
        return withoutTests(parser.parse());
    } catch (const CompileFailure& error) {
        if (error.kind != FailureKind::IllegalState && error.kind != FailureKind::IllegalArgument && error.kind != FailureKind::NumberFormat) throw;
        return std::nullopt;
    }
}

}  // namespace

// -- The interface ------------------------------------------------------------------------

OrderedSet<std::string> PackageInterface::copiedSpecs() const {
    OrderedSet<std::string> out;
    for (const SpecImpl& impl : specImpls) {
        if (impl.methods.contains(ValueCopies::COPIED_VIEW + impl.spec)) out.add(impl.spec);
    }
    return out;
}

std::string PackageInterface::render() const {
    std::string out;
    auto record = [&](std::initializer_list<std::string> fields) {
        bool first = true;
        for (const std::string& field : fields) {
            if (!first) out += '\t';
            first = false;
            out += escape(field);
        }
        out += '\n';
    };
    auto recordAll = [&](const std::vector<std::string>& fields) {
        for (size_t i = 0; i < fields.size(); i++) {
            if (i > 0) out += '\t';
            out += escape(fields[i]);
        }
        out += '\n';
    };
    record({FORMAT, str(VERSION)});
    record({"key", key});
    for (const std::string& root : sortedNames(roots)) record({"root", root});
    for (const std::string& name : sortedNames(keep)) record({"keep", name});
    for (const auto& [name, declaration] : sortedByKey(functions)) record({"function", name, declaration});
    for (const auto& [name, canonical] : sortedByKey(lowered)) record({"lowered", name, canonical});
    for (const auto& [name, demand] : sortedByKey(demands)) {
        record({"demand", name, words(demand.names), words(demand.members), words(demand.operators), words(demand.types)});
    }
    for (const auto& [name, reads] : sortedByKey(elementReads)) record({"reads", name, joinInts(reads)});
    for (const auto& [name, looks] : sortedByKey(views.looked)) record({"looks", name, joinInts(looks)});
    for (const auto& [name, changes] : sortedByKey(views.changed)) record({"changes", name, joinInts(changes)});
    for (const std::string& name : sortedNames(texts.quiet)) record({"quiet", name});
    for (const auto& [type, id] : sortedByKey(typeIds)) record({"typeid", type, str(id)});
    for (const SpecImpl& impl : specImpls) {
        std::vector<std::string> fields = {"spec", impl.spec, impl.type};
        for (const auto& [method, function] : sortedByKey(impl.methods)) {
            fields.push_back(method);
            fields.push_back(function);
        }
        recordAll(fields);
    }
    for (const auto& [type, needs] : witnesses) record({"witness", IrTypeCodec::encode(type), joinSorted(needs, ",")});
    for (const std::string& name : sortedNames(witnessDispatchers)) record({"dispatcher", name});
    for (const auto& [id, name] : sortedByKey(naming)) record({"naming", id, name});
    for (const auto& [name, line] : sortedByKey(imports)) record({"import", name, line});
    for (const auto& [name, line] : sortedByKey(types)) record({"type", name, line});
    for (const auto& [name, line] : sortedByKey(supplies)) record({"supply", name, line});
    for (const std::string& part : parts) record({"part", part});
    auto facts = [&](const char* kind, const OwnershipCleanup::Facts& facts) {
        std::vector<std::string> names;
        for (const auto& [name, _] : facts.kept) names.push_back(name);
        for (const std::string& name : sortedNames(names)) {
            const OrderedSet<int32_t>* returned = facts.returned.get(name);
            record({kind, name, joinInts(*facts.kept.get(name)), returned ? joinInts(*returned) : "",
                    facts.fresh.contains(name) ? "fresh" : facts.passing.contains(name) ? "passing" : "-", facts.handed.contains(name) ? "handed" : "-"});
        }
    };
    facts("owns", ownership);
    facts("expects", expectations);
    record({"end"});
    return out;
}

std::optional<PackageInterface> PackageInterface::parse(Arena& arena, const std::string& text) {
    std::vector<std::vector<std::string>> lines;
    for (const std::string& line : split(text, "\n")) {
        if (line.empty()) continue;
        std::vector<std::string> fields;
        for (const std::string& field : split(line, "\t")) fields.push_back(unescape(field));
        lines.push_back(std::move(fields));
    }
    if (lines.empty() || lines.front() != std::vector<std::string>{FORMAT, str(VERSION)} || lines.back() != std::vector<std::string>{"end"}) {
        return std::nullopt;
    }
    PackageInterface out;
    for (size_t l = 1; l + 1 < lines.size(); l++) {
        const std::vector<std::string>& fields = lines[l];
        auto at = [&](size_t i) { return i < fields.size() ? fields[i] : std::string(); };
        const std::string& kind = fields[0];
        if (kind == "key") {
            out.key = at(1);
        } else if (kind == "root") {
            out.roots.add(at(1));
        } else if (kind == "keep") {
            out.keep.add(at(1));
        } else if (kind == "function") {
            out.functions.set(at(1), at(2));
        } else if (kind == "lowered") {
            out.lowered.set(at(1), at(2));
        } else if (kind == "demand") {
            out.demands.set(at(1), IrOptimizer::Demand{wordSet(at(2)), wordSet(at(3)), wordSet(at(4)), wordSet(at(5))});
        } else if (kind == "reads") {
            out.elementReads.set(at(1), ints(at(2)));
        } else if (kind == "looks") {
            out.views.looked.set(at(1), ints(at(2)));
        } else if (kind == "changes") {
            out.views.changed.set(at(1), ints(at(2)));
        } else if (kind == "quiet") {
            out.texts.quiet.add(at(1));
        } else if (kind == "typeid") {
            out.typeIds.set(at(1), parseIntStrict(at(2), 10));
        } else if (kind == "spec") {
            SpecImpl impl{at(1), at(2), {}};
            for (size_t i = 3; i + 1 < fields.size(); i += 2) impl.methods.set(fields[i], fields[i + 1]);
            out.specImpls.push_back(std::move(impl));
        } else if (kind == "witness") {
            IrType type = IrTypeCodec::decode(arena, at(1));
            OrderedSet<std::string> needs;
            for (const std::string& need : split(at(2), ",")) {
                if (!need.empty()) needs.add(need);
            }
            out.witnesses.push_back({type, needs});
        } else if (kind == "dispatcher") {
            out.witnessDispatchers.add(at(1));
        } else if (kind == "naming") {
            out.naming.set(at(1), at(2));
        } else if (kind == "import") {
            out.imports.set(at(1), at(2));
        } else if (kind == "type") {
            out.types.set(at(1), at(2));
        } else if (kind == "supply") {
            out.supplies.set(at(1), at(2));
        } else if (kind == "part") {
            out.parts.push_back(at(1));
        } else if (kind == "owns" || kind == "expects") {
            OwnershipCleanup::Facts& facts = kind == "owns" ? out.ownership : out.expectations;
            facts.kept.set(at(1), ints(at(2)));
            facts.returned.set(at(1), ints(at(3)));
            if (at(4) == "fresh") facts.fresh.add(at(1));
            if (at(4) == "fresh" || at(4) == "passing") facts.passing.add(at(1));
            if (at(5) == "handed") facts.handed.add(at(1));
        } else {
            return std::nullopt;
        }
    }
    return out;
}

std::pair<Program, OrderedSet<std::string>> PackageInterface::mark(Arena& arena, const Program& program, const OrderedSet<std::string>& lowered) {
    if (lowered.empty()) return {program, {}};
    OrderedSet<std::string> marked;
    OrderedSet<std::string> overloaded;
    for (const TopLevel& item : program.items) {
        const TopLevelImpl* impl = as<TopLevelImpl>(item);
        if (!impl) continue;
        std::vector<std::string> names;
        for (const FuncDecl& method : impl->methods) names.push_back(method.name);
        if (ctorCount(names) > 1) overloaded.add(impl->typeName);
    }
    Program out = program;
    out.items.clear();
    for (const TopLevel& item : program.items) {
        if (const TopLevelFunc* func = as<TopLevelFunc>(item)) {
            if (!func->decl.isInline && lowered.contains(func->decl.name)) {
                marked.add(func->decl.name);
                TopLevelFunc copy = *func;
                copy.decl.precompiled = true;
                out.items.push_back(TopLevel(make(arena, std::move(copy))));
            } else {
                out.items.push_back(item);
            }
        } else if (const TopLevelImpl* impl = as<TopLevelImpl>(item)) {
            if (impl->isBridge) {
                out.items.push_back(item);
                continue;
            }
            TopLevelImpl copy = *impl;
            for (FuncDecl& method : copy.methods) {
                std::string name = memberSymbol(impl->typeName, method, overloaded.contains(impl->typeName));
                if (!method.isInline && lowered.contains(name)) {
                    marked.add(name);
                    method.precompiled = true;
                }
            }
            out.items.push_back(TopLevel(make(arena, std::move(copy))));
        } else if (const TopLevelSolo* solo = as<TopLevelSolo>(item)) {
            TopLevelSolo copy = *solo;
            for (FuncDecl& method : copy.methods) {
                std::string name = memberSymbol(solo->name, method, false);
                if (!method.isInline && lowered.contains(name)) {
                    marked.add(name);
                    method.precompiled = true;
                }
            }
            out.items.push_back(TopLevel(make(arena, std::move(copy))));
        } else {
            out.items.push_back(item);
        }
    }
    return {out, marked};
}

std::optional<OrderedSet<int32_t>> InterfaceContext::elementReads(const std::string& name) const {
    if (!codegen) return std::nullopt;
    return codegen->elementReadsOf(name);
}

SpecViews::Facts InterfaceContext::views() const { return codegen ? codegen->viewFacts() : SpecViews::Facts{}; }

TextCleanup::Facts InterfaceContext::texts() const { return codegen ? codegen->textFacts() : TextCleanup::Facts{}; }

// -- The build ----------------------------------------------------------------------------

namespace {

const char* const SPEC_DISPATCHER = "__dyn_";

struct Build {
    PackageBuild::Store& store;
    const std::string& compilerIdentity;
    bool warningsAsErrors;

    /** The program on an interface, or why it cannot be. */
    struct OnInterface {
        bool built = false;
        std::vector<LlvmUnits::Part> parts;
        OrderedSet<std::string> missing;
        OrderedSet<std::string> functions;
        std::string reason;
    };

    CompileResult compileWith(const std::vector<LibrarySource>& libraries, const std::string& entry,
                                     const OrderedMap<std::string, std::string>& defines, bool release, InterfaceContext& context,
                                     Arena& arena) {
        Compiler compiler(libraries);
        compiler.tests = false;
        compiler.warningsAsErrors = warningsAsErrors;
        return compiler.compileWithContext(arena, entry, defines, release, context);
    }

    PackageBuild::Result whole(const std::string& entry, const std::vector<LibrarySource>& libraries, int32_t parts,
                               const OrderedMap<std::string, std::string>& defines, bool release, std::vector<std::string> notes,
                               std::vector<std::string> prepare = {}) {
        Arena arena;
        InterfaceContext context;
        CompileResult result = compileWith(libraries, entry, defines, release, context, arena);
        if (!result.success) return {std::nullopt, result.errors};
        if (const std::string* error = result.backendErrors.get("llvm")) {
            return {std::nullopt, {"llvm target is unsupported for this program: " + *error}};
        }
        return {PackageBuild::Outcome{LlvmUnits::split(result.llvm, parts), {}, std::move(prepare), std::move(notes)}, {}};
    }

    OnInterface onInterface(Arena& arena, const std::string& entry, const std::vector<LibrarySource>& libraries, const PackageInterface& iface,
                            const OrderedSet<std::string>& packageModules, const OrderedSet<std::string>& programModules,
                            const OrderedSet<std::string>& declared, int32_t parts, const OrderedMap<std::string, std::string>& defines,
                            bool release) {
        auto refused = [](std::string reason) {
            OnInterface out;
            out.reason = std::move(reason);
            return out;
        };
        InterfaceContext context;
        context.use = &iface;
        CompileResult result = compileWith(libraries, entry, defines, release, context, arena);
        if (!result.success) {
            return refused("the program does not compile on it (" + takeUtf16(result.errors.empty() ? "" : result.errors.front(), 200) + ")");
        }
        if (const std::string* error = result.backendErrors.get("llvm")) return refused("llvm: " + *error);
        if (context.mismatch) return refused(*context.mismatch);

        // Names: the packages' declarations must be named as the interface named
        // them, and none of the program's own may take a name the interface's
        // code uses.
        for (const auto& [id, name] : context.naming) {
            std::string module = moduleOfIdentity(id);
            if (packageModules.contains(module)) {
                const std::string* expected = iface.naming.get(id);
                if (!expected) continue;
                if (*expected != name) return refused(id + " is '" + name + "' here, '" + *expected + "' in the interface");
            } else if (programModules.contains(module) &&
                       (iface.lowered.contains(name) || iface.functions.contains(name) || iface.imports.contains(name))) {
                return refused("the program's " + id + " takes the name '" + name + "' the interface uses");
            }
        }
        for (const std::string& name : declared) {
            if (iface.lowered.contains(name) || iface.functions.contains(name)) {
                return refused("the program's '" + name + "' takes a name the interface uses");
            }
        }

        // Spec implementations the interface's code may dispatch to must be the program's too.
        std::unordered_map<std::string, OrderedMap<std::string, std::string>> tables;
        for (const IrSpecTable& table : result.optimizedIr->specTables) {
            for (const IrSpecImpl& impl : table.impls) tables[table.specName + '\0' + impl.typeName] = impl.methodFuncs;
        }
        for (const PackageInterface::SpecImpl& impl : iface.specImpls) {
            auto here = tables.find(impl.spec + '\0' + impl.type);
            if (here == tables.end()) {
                return refused("the program does not implement " + impl.spec + " for " + impl.type + " as the interface does");
            }
            if (!sameEntries(here->second, impl.methods)) {
                return refused(impl.type + "'s " + impl.spec + " methods are " + pairsText(here->second) + " here, " + pairsText(impl.methods) +
                               " in the interface");
            }
        }

        // What the interface's code assumed of the program's functions it calls.
        const OwnershipCleanup::Facts& facts = context.ownership;
        for (const auto& [name, kept] : iface.expectations.kept) {
            const OrderedSet<int32_t>* keptHere = facts.kept.get(name);
            if (!keptHere) continue;
            const OrderedSet<int32_t>* returnedHere = facts.returned.get(name);
            const OrderedSet<int32_t>* returnedThere = iface.expectations.returned.get(name);
            bool same = sameInts(*keptHere, kept) && returnedHere && sameInts(*returnedHere, returnedThere ? *returnedThere : OrderedSet<int32_t>{}) &&
                        facts.fresh.contains(name) == iface.expectations.fresh.contains(name) &&
                        facts.passing.contains(name) == iface.expectations.passing.contains(name) &&
                        facts.handed.contains(name) == iface.expectations.handed.contains(name);
            if (!same) return refused("@" + name + " keeps, returns or allocates otherwise than the interface's code assumes");
        }
        const SpecViews::Facts views = context.views();
        for (const auto& [name, looks] : iface.views.looked) {
            if (!iface.imports.contains(name)) continue;
            const OrderedSet<int32_t>* here = views.looked.get(name);
            const OrderedSet<int32_t>* changed = views.changed.get(name);
            const OrderedSet<int32_t>* copied = iface.views.changed.get(name);
            for (int32_t index : looks) {
                if (!here || !here->contains(index)) return refused("@" + name + " may keep a view the interface's code takes back");
                if (changed && changed->contains(index) && !(copied && copied->contains(index))) {
                    return refused("@" + name + " may change a value the interface's code shows it");
                }
            }
        }
        const TextCleanup::Facts texts = context.texts();
        for (const std::string& name : iface.texts.quiet) {
            if (!iface.imports.contains(name) || texts.quiet.contains(name)) continue;
            return refused("@" + name + " may let go of a text the interface's code goes on reading");
        }

        // The module against the interface's parts: signatures, what they use, types.
        LlvmUnits::Listing listing = LlvmUnits::listing(result.llvm);
        for (const auto& [name, declaration] : iface.functions) {
            if (listing.functions.contains(name)) return refused("the program defines @" + name + ", which the interface precompiled");
            const std::string* here = listing.declarations.get(name);
            if (!here) continue;
            if (*here != declaration) return refused("@" + name + " is '" + *here + "' here, '" + declaration + "' in the interface");
        }
        std::string supplied;
        for (const auto& [name, line] : iface.imports) {
            const std::string* here = nullptr;
            if (listing.functions.contains(name) && !listing.localFunctions.contains(name)) {
                here = listing.functions.get(name);
            } else if (listing.variables.contains(name) && !contains(*listing.variableDefinitions.get(name), " = external ")) {
                here = listing.variables.get(name);
            }
            if (!here) {
                const std::string* supply = iface.supplies.get(name);
                if (!supply) return refused("the program does not define @" + name + ", which the interface's code uses");
                supplied += *supply + "\n";
                continue;
            }
            if (*here != line) return refused("@" + name + " is '" + *here + "' here, '" + line + "' in the interface's code");
        }
        for (const auto& [name, definition] : iface.types) {
            const std::string* here = listing.types.get(name);
            if (!here) continue;
            if (*here != definition) return refused("%" + name + " is laid out as '" + *here + "' here, '" + definition + "' in the interface");
        }

        std::string module = supplied.empty() ? result.llvm : result.llvm + "\n" + supplied;
        OnInterface out;
        out.built = true;
        for (const std::string& id : context.injected) {
            if (packageModules.contains(moduleOfIdentity(id)) && !iface.roots.contains(id)) out.missing.add(id);
        }
        out.parts = LlvmUnits::split(module, parts);
        for (const IrFunction* function : result.optimizedIr->functions()) out.functions.add(function->name);
        return out;
    }

    /**
     * Compiles the packages for the program [entry] names them in, keeps the
     * interface under [key], and returns it; none (with a note, and a mark so
     * later builds do not try again) when they do not compile on their own.
     */
    std::optional<PackageInterface> makeInterface(const std::string& key, const std::string& entry, const std::vector<LibrarySource>& packageLibraries,
                                                  const OrderedSet<std::string>& programModules, const OrderedSet<std::string>& declared,
                                                  const OrderedSet<std::string>& foreignSymbols,
                                                  const std::vector<std::pair<std::string, std::string>>& roots, const OrderedSet<std::string>& keep,
                                                  const OrderedMap<std::string, std::string>& defines, bool release, int32_t parts,
                                                  const OrderedSet<std::string>& keepFiles, std::vector<std::string>& notes) {
        Arena arena;
        InterfaceContext context;
        context.packages = InterfaceContext::Packages{programModules, declared, foreignSymbols, roots, keep};
        CompileResult result;
        try {
            result = compileWith(packageLibraries, entry, defines, release, context, arena);
        } catch (const CompileFailure& error) {
            if (error.kind != FailureKind::IllegalState) throw;
            result = CompileResult{};
            result.errors = {error.message};
        }
        std::optional<std::string> failure;
        if (!result.success) {
            failure = result.errors.empty() ? "unknown error" : result.errors.front();
        } else if (const std::string* error = result.backendErrors.get("llvm")) {
            failure = "llvm: " + *error;
        }
        if (failure) {
            notes.push_back("package interface not made: the packages do not compile on their own (" + *failure + ")");
            store.write(key + "/" + PackageBuild::FAILED, *failure + "\n");
            return std::nullopt;
        }
        const std::string& module = result.llvm;
        LlvmUnits::Listing listing = LlvmUnits::listing(module);
        const OrderedMap<std::string, std::string>& canonical = context.functionNames;
        // Left to the program: code that enumerates the program, the dispatchers
        // over every type, the runtime and the per-part copies.
        std::unordered_set<std::string> programOwned;
        for (const OrderedSet<std::string>* names : {&context.enumerating, &context.witnessDispatchers}) {
            for (const std::string& name : *names) {
                if (const std::string* lowered = canonical.get(name)) programOwned.insert(*lowered);
            }
        }
        std::vector<const IrFunction*> functions = result.optimizedIr->functions();
        OrderedSet<std::string> precompiled;
        std::unordered_set<std::string> irFunctions;
        for (const IrFunction* function : functions) {
            const std::string& name = function->name;
            irFunctions.insert(name);
            if (listing.functions.contains(name) && !listing.localFunctions.contains(name) && !LlvmUnits::isCopied(name) &&
                !startsWith(name, "__azora_") && name != "main" && !programOwned.count(name)) {
                precompiled.add(name);
            }
        }
        // What the code generator wrote beside the program's functions and the
        // same for any program - an intrinsic's body - goes with the parts. The
        // spec dispatchers cover every implementation, so they are the program's.
        OrderedSet<std::string> helpers;
        for (const auto& [name, _] : listing.functions) {
            if (!irFunctions.count(name) && !listing.localFunctions.contains(name) && !LlvmUnits::isCopied(name) && !startsWith(name, "__azora_") &&
                !startsWith(name, SPEC_DISPATCHER)) {
                helpers.add(name);
            }
        }
        std::vector<LlvmUnits::Part> packageParts;
        for (LlvmUnits::Part& part : LlvmUnits::splitOnly(module, parts, precompiled, helpers)) {
            if (part.name != LlvmUnits::GLOBALS) packageParts.push_back(std::move(part));
        }
        // What the parts define, declare and lay out.
        std::unordered_set<std::string> defined;
        OrderedMap<std::string, std::string> used;
        OrderedMap<std::string, std::string> types;
        for (const LlvmUnits::Part& part : packageParts) {
            LlvmUnits::Listing partListing = LlvmUnits::listing(part.text);
            for (const auto& [name, _] : partListing.functions) {
                if (!partListing.localFunctions.contains(name)) defined.insert(name);
            }
            for (const auto& [name, line] : partListing.declarations) used.set(name, line);
            for (const auto& [name, definition] : partListing.variableDefinitions) {
                if (contains(definition, " = external ")) used.set(name, definition);
            }
            for (const auto& [name, definition] : partListing.types) {
                if (!(startsWith(name, "azora.") && endsWithNumber(name))) types.set(name, definition);
            }
        }
        std::unordered_set<std::string> globals;
        for (const IrStmt& stmt : result.optimizedIr->globals()) {
            if (const IrStmtVarDecl* decl = as<IrStmtVarDecl>(stmt)) globals.insert(decl->name);
            else if (const IrStmtFinDecl* fin = as<IrStmtFinDecl>(stmt)) globals.insert(fin->name);
            else if (const IrStmtLetDecl* let = as<IrStmtLetDecl>(stmt)) globals.insert(let->name);
        }
        OrderedMap<std::string, std::string> imports;
        OrderedMap<std::string, std::string> supplies;
        for (const auto& [name, line] : used) {
            if (defined.count(name)) continue;
            bool ownFunction = listing.functions.contains(name) && !listing.localFunctions.contains(name);
            bool ownVariable = listing.variables.contains(name);
            if (!ownFunction && !ownVariable) continue;  // the system's: the linker finds it
            const std::string* variable = listing.variables.get(name);
            imports.set(name, startsWith(line, "declare ") ? line : variable ? *variable : line);
            if (ownVariable && !globals.count(name)) supplies.set(name, *listing.variableDefinitions.get(name));
        }
        OrderedMap<std::string, std::string> lowered;
        for (const auto& [name, target] : canonical) {
            if (precompiled.contains(target)) lowered.set(name, target);
        }
        IrOptimizer demandsOf;
        OrderedMap<std::string, IrOptimizer::Demand> demands = demandsOf.demandsOf(*result.optimizedIr, precompiled);
        OrderedMap<std::string, OrderedSet<int32_t>> reads;
        for (const std::string& name : precompiled) {
            if (std::optional<OrderedSet<int32_t>> found = context.elementReads(name)) reads.set(name, *found);
        }
        const SpecViews::Facts seen = context.views();
        SpecViews::Facts views;
        for (const IrFunction* function : functions) {
            if (!precompiled.contains(function->name) && !imports.contains(function->name)) continue;
            const OrderedSet<int32_t>* looks = seen.looked.get(function->name);
            if (!looks || looks->empty()) continue;
            views.looked.set(function->name, *looks);
            if (const OrderedSet<int32_t>* changes = seen.changed.get(function->name)) views.changed.set(function->name, *changes);
        }
        const TextCleanup::Facts found = context.texts();
        TextCleanup::Facts texts;
        for (const std::string& name : found.quiet) {
            if (precompiled.contains(name) || imports.contains(name)) texts.quiet.add(name);
        }
        std::vector<PackageInterface::SpecImpl> specImpls;
        for (const IrSpecTable& table : result.optimizedIr->specTables) {
            for (const IrSpecImpl& impl : table.impls) specImpls.push_back({table.specName, impl.typeName, impl.methodFuncs});
        }
        std::vector<std::pair<std::string, std::string>> partFiles;
        for (const LlvmUnits::Part& part : packageParts) partFiles.push_back({Sha256::hex(part.text).substr(0, 24) + ".ll", part.text});
        for (const auto& [file, text] : partFiles) {
            if (store.read(key + "/" + file) != text) store.write(key + "/" + file, text);
        }
        PackageInterface iface;
        iface.key = key;
        for (const auto& [module, name] : roots) iface.roots.add(module + "::" + name);
        iface.keep = keep;
        for (const std::string& name : precompiled) iface.functions.set(name, *listing.functions.get(name));
        iface.lowered = lowered;
        iface.demands = demands;
        iface.elementReads = reads;
        iface.views = views;
        iface.texts = texts;
        iface.typeIds = context.typeIds;
        iface.specImpls = specImpls;
        iface.witnesses = context.witnessTable;
        iface.witnessDispatchers = context.witnessDispatchers;
        iface.naming = context.naming;
        iface.imports = imports;
        iface.types = types;
        iface.supplies = supplies;
        for (const auto& [file, _] : partFiles) iface.parts.push_back(file);
        auto factsOf = [&](auto&& keeps) {
            OwnershipCleanup::Facts out;
            for (const auto& [name, kept] : context.ownership.kept) {
                if (keeps(name)) out.kept.set(name, kept);
            }
            for (const auto& [name, returned] : context.ownership.returned) {
                if (keeps(name)) out.returned.set(name, returned);
            }
            for (const std::string& name : context.ownership.fresh) {
                if (keeps(name)) out.fresh.add(name);
            }
            for (const std::string& name : context.ownership.passing) {
                if (keeps(name)) out.passing.add(name);
            }
            for (const std::string& name : context.ownership.handed) {
                if (keeps(name)) out.handed.add(name);
            }
            return out;
        };
        iface.ownership = factsOf([&](const std::string& name) { return precompiled.contains(name); });
        iface.expectations = factsOf([&](const std::string& name) { return imports.contains(name); });
        store.write(key + "/" + PackageBuild::INTERFACE, iface.render());
        // Parts of an earlier interface for these sources, unless this build links them.
        OrderedSet<std::string> current;
        for (const std::string& part : iface.parts) current.add(part);
        for (const std::string& file : keepFiles) current.add(file);
        current.add(PackageBuild::INTERFACE);
        current.add(PackageBuild::FAILED);
        for (const std::string& name : store.list(key)) {
            if (!current.contains(name)) store.remove(key + "/" + name);
        }
        notes.push_back("package interface made: " + str((int32_t)precompiled.size()) + " functions in " + str((int32_t)iface.parts.size()) + " parts");
        return iface;
    }

    /** Everything the interface's code follows from, hashed. */
    std::string key(const Program& program, const OrderedSet<std::string>& programModules, const OrderedSet<std::string>& declared,
                    const OrderedSet<std::string>& foreignSymbols, const std::vector<LibrarySource>& packages, const OrderedMap<std::string, std::string>& defines, bool release) {
        Sha256 hash;
        auto field = [&](const std::string& text) {
            hash.update(text);
            hash.update(std::string_view("\0", 1));
        };
        field(std::string(PackageInterface::FORMAT) + " " + str(PackageInterface::VERSION));
        field(compilerIdentity);
        if (warningsAsErrors) field("--warnings-as-errors");
        field(release ? "release" : "debug");
        std::vector<const LibrarySource*> sources;
        for (const LibrarySource& source : packages) sources.push_back(&source);
        std::stable_sort(sources.begin(), sources.end(), [](const LibrarySource* a, const LibrarySource* b) { return lessUtf16(a->path, b->path); });
        for (const LibrarySource* source : sources) {
            field(source->path);
            field(source->source);
        }
        const StdlibTree& std = AzStdlib::tree();
        field(std.version);
        std::vector<const StdlibFile*> files;
        for (const StdlibFile& file : std.files) files.push_back(&file);
        std::stable_sort(files.begin(), files.end(), [](const StdlibFile* a, const StdlibFile* b) { return lessUtf16(a->path, b->path); });
        for (const StdlibFile* file : files) {
            field(file->path);
            field(file->source);
        }
        for (const auto& [name, value] : sortedByKey(defines)) field(name + "=" + value);
        field(program.moduleName.value_or(""));
        for (const std::string& module : sortedNames(programModules)) field("module " + module);
        // What each import binds - not where it is written.
        for (const TopLevel& item : program.items) {
            const TopLevelUseImport* use = as<TopLevelUseImport>(item);
            if (!use) continue;
            std::vector<const ImportSpec*> leaves;
            for (const ImportSpec& spec : use->specs) importLeaves(spec, leaves);
            std::string text;
            for (size_t i = 0; i < leaves.size(); i++) {
                const ImportSpec& spec = *leaves[i];
                if (i > 0) text += ";";
                std::string without = "[";
                std::vector<std::string> sorted = sortedNames(spec.without);
                for (size_t w = 0; w < sorted.size(); w++) without += (w > 0 ? ", " : "") + sorted[w];
                without += "]";
                text += spec.path + (spec.selector.kind == SelectorKind::All ? "*" : "") + "-" + without + "=" + spec.alias.value_or("");
            }
            std::string condition = use->condition ? withoutPositions(recordText(use->condition)) : "";
            field("import " + std::string(use->exported ? "true" : "false") + " " + condition + " " + text);
        }
        for (const std::string& name : sortedNames(declared)) field("declares " + name);
        for (const std::string& name : sortedNames(foreignSymbols)) field("links " + name);
        return hash.hex();
    }

    /** Whether the members are the same, but for those that copy a value: each side has the ones its own code asks for. */
    static bool sameEntries(const OrderedMap<std::string, std::string>& a, const OrderedMap<std::string, std::string>& b) {
        auto within = [](const OrderedMap<std::string, std::string>& some, const OrderedMap<std::string, std::string>& all) {
            for (const auto& [key, value] : some) {
                if (startsWith(key, ValueCopies::COPIED_VIEW)) continue;
                const std::string* other = all.get(key);
                if (!other || *other != value) return false;
            }
            return true;
        };
        return within(a, b) && within(b, a);
    }

    static bool sameInts(const OrderedSet<int32_t>& a, const OrderedSet<int32_t>& b) {
        if (a.size() != b.size()) return false;
        for (int32_t value : a) {
            if (!b.contains(value)) return false;
        }
        return true;
    }
};

}  // namespace

PackageBuild::Result PackageBuild::compile(const std::string& entry, const std::vector<LibrarySource>& libraries, int32_t parts,
                                           const OrderedMap<std::string, std::string>& defines, bool release) {
    Build build{store, compilerIdentity, warningsAsErrors};
    std::vector<std::string> notes;
    std::vector<LibrarySource> packageLibraries;
    std::vector<LibrarySource> programLibraries;
    for (const LibrarySource& library : libraries) (isPackageSource(library) ? packageLibraries : programLibraries).push_back(library);
    OrderedSet<std::string> programModules;
    for (const LibrarySource& library : programLibraries) {
        if (std::optional<std::string> module = moduleOf(library.source)) programModules.add(*module);
    }
    OrderedSet<std::string> packageModules;
    for (const LibrarySource& library : packageLibraries) {
        if (std::optional<std::string> module = moduleOf(library.source)) packageModules.add(*module);
    }
    Arena arena;
    std::optional<Program> program = parsed(arena, entry);
    if (!program || packageLibraries.empty()) return build.whole(entry, libraries, parts, defines, release, notes);
    // A name the program declares matters to the packages only where one of
    // theirs, or the standard library's, is spelled the same: that one then
    // takes its module's identity. Other names leave the interface as it is.
    std::unordered_set<std::string> spelled;
    for (const LibrarySource& library : packageLibraries) identifiers(library.source, spelled);
    for (const StdlibFile& file : AzStdlib::tree().files) identifiers(file.source, spelled);
    OrderedSet<std::string> programDeclared = programDeclaredNames(*program);
    OrderedSet<std::string> declared;
    for (const std::string& name : programDeclared) {
        if (spelled.count(name)) declared.add(name);
    }
    // So does a symbol its foreign bridges link to, in its own file or in a module of its own.
    OrderedSet<std::string> foreignSymbols;
    auto addForeignSymbols = [&](const Program& from) {
        OrderedSet<std::string> symbols;
        for (const TopLevel& item : from.items) collectForeignSymbols(item, symbols);
        for (const std::string& name : symbols) {
            if (spelled.count(name)) foreignSymbols.add(name);
        }
    };
    addForeignSymbols(*program);
    for (const LibrarySource& library : programLibraries) {
        if (!contains(library.source, "bridge")) continue;
        if (std::optional<Program> module = parsed(arena, library.source)) addForeignSymbols(*module);
    }
    std::string key = build.key(*program, programModules, declared, foreignSymbols, packageLibraries, defines, release);
    // Interfaces made for other states of the packages are not used again.
    for (const std::string& name : store.list("")) {
        if (name != key) store.remove(name);
    }

    std::optional<std::string> failed = store.read(key + "/" + FAILED);
    std::optional<PackageInterface> existing;
    if (std::optional<std::string> text = store.read(key + "/" + INTERFACE)) {
        existing = PackageInterface::parse(arena, *text);
        if (existing && existing->key != key) existing.reset();
    }
    if (existing) {
        Arena compileArena;
        Build::OnInterface built = build.onInterface(compileArena, entry, libraries, *existing, packageModules, programModules, programDeclared, parts,
                                                     defines, release);
        if (built.built) {
            notes.push_back("package interface used: " + str((int32_t)existing->functions.size()) + " functions precompiled");
            std::vector<std::string> prepare;
            if (!built.missing.empty() && !failed) {
                // The program now uses package declarations the interface
                // lacks; it compiled them itself, and the interface is made
                // again with them for the next build.
                notes.push_back("package interface extended by " + str((int32_t)built.missing.size()) + " declarations");
                std::vector<std::pair<std::string, std::string>> roots;
                OrderedSet<std::string> seen;
                auto addRoot = [&](const std::string& text) {
                    std::optional<std::pair<std::string, std::string>> root = identity(text);
                    if (root && seen.add(root->first + "::" + root->second)) roots.push_back(*root);
                };
                for (const std::string& root : existing->roots) addRoot(root);
                for (const std::string& root : built.missing) addRoot(root);
                OrderedSet<std::string> keep = existing->keep;
                for (const std::string& name : built.functions) keep.add(name);
                OrderedSet<std::string> keepFiles;
                for (const std::string& part : existing->parts) keepFiles.add(part);
                std::optional<PackageInterface> remade = build.makeInterface(key, entry, packageLibraries, programModules, declared, foreignSymbols, roots, keep,
                                                                             defines, release, parts, keepFiles, notes);
                if (remade) {
                    for (const std::string& part : remade->parts) prepare.push_back(key + "/" + part);
                }
            }
            std::vector<std::string> link;
            for (const std::string& part : existing->parts) link.push_back(key + "/" + part);
            return {Outcome{std::move(built.parts), std::move(link), std::move(prepare), std::move(notes)}, {}};
        }
        notes.push_back("package interface not used: " + built.reason);
        // Its objects stay compiled for the builds that can use it again.
        std::vector<std::string> prepare;
        for (const std::string& part : existing->parts) prepare.push_back(key + "/" + part);
        return build.whole(entry, libraries, parts, defines, release, notes, prepare);
    }

    // No interface yet: the whole program now, and the interface from what it reached.
    Arena compileArena;
    InterfaceContext context;
    CompileResult result = build.compileWith(libraries, entry, defines, release, context, compileArena);
    if (!result.success) return {std::nullopt, result.errors};
    if (const std::string* error = result.backendErrors.get("llvm")) {
        return {std::nullopt, {"llvm target is unsupported for this program: " + *error}};
    }
    std::vector<std::string> prepare;
    if (!failed) {
        std::vector<std::pair<std::string, std::string>> roots;
        OrderedSet<std::string> seen;
        for (const std::string& injected : context.injected) {
            std::optional<std::pair<std::string, std::string>> root = identity(injected);
            if (root && packageModules.contains(root->first) && seen.add(root->first + "::" + root->second)) roots.push_back(*root);
        }
        OrderedSet<std::string> keep;
        for (const IrFunction* function : result.optimizedIr->functions()) keep.add(function->name);
        std::optional<PackageInterface> made =
            build.makeInterface(key, entry, packageLibraries, programModules, declared, foreignSymbols, roots, keep, defines, release, parts, {}, notes);
        if (made) {
            for (const std::string& part : made->parts) prepare.push_back(key + "/" + part);
        }
    } else {
        notes.push_back("package interface unavailable: " + trim(*failed));
    }
    return {Outcome{LlvmUnits::split(result.llvm, parts), {}, std::move(prepare), std::move(notes)}, {}};
}

namespace {

bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\x0B' || c == '\f' || c == '\r'; }

}  // namespace

std::optional<std::string> PackageBuild::moduleOf(const std::string& source) {
    // The first line from which `\s*((export|exposed|confined|protected)\s+)*module\s+[A-Za-z_][\w.]*`
    // matches (whitespace may run across lines).
    auto matchAt = [&](size_t at) -> std::optional<std::string> {
        size_t p = at;
        while (p < source.size() && isSpace(source[p])) p++;
        while (true) {
            bool advanced = false;
            for (const char* keyword : {"export", "exposed", "confined", "protected"}) {
                size_t length = std::char_traits<char>::length(keyword);
                if (source.compare(p, length, keyword) == 0 && p + length < source.size() && isSpace(source[p + length])) {
                    p += length;
                    while (p < source.size() && isSpace(source[p])) p++;
                    advanced = true;
                    break;
                }
            }
            if (!advanced) break;
        }
        if (source.compare(p, 6, "module") != 0) return std::nullopt;
        p += 6;
        if (p >= source.size() || !isSpace(source[p])) return std::nullopt;
        while (p < source.size() && isSpace(source[p])) p++;
        if (p >= source.size()) return std::nullopt;
        if (!isWordStart(source[p])) return std::nullopt;
        size_t end = p + 1;
        while (end < source.size() && (isWordPart(source[end]) || source[end] == '.')) end++;
        return source.substr(p, end - p);
    };
    // A line starts at the text's start and after each line terminator: \n,
    // \r, U+0085, U+2028 and U+2029.
    size_t at = 0;
    while (true) {
        if (std::optional<std::string> found = matchAt(at)) return found;
        size_t next = at;
        while (true) {
            if (next >= source.size()) return std::nullopt;
            unsigned char c = (unsigned char)source[next];
            if (c == '\n' || c == '\r') {
                next += 1;
                break;
            }
            if (c == 0xC2 && next + 1 < source.size() && (unsigned char)source[next + 1] == 0x85) {
                next += 2;
                break;
            }
            if (c == 0xE2 && next + 2 < source.size() && (unsigned char)source[next + 1] == 0x80 &&
                ((unsigned char)source[next + 2] == 0xA8 || (unsigned char)source[next + 2] == 0xA9)) {
                next += 3;
                break;
            }
            next++;
        }
        at = next;
    }
}

// -- Types as text ------------------------------------------------------------------------

namespace IrTypeCodec {

namespace {

/** A name with no space in it: `%` and space written as `%25` and `%20`. */
std::string quote(const std::string& name) {
    if (name.empty()) return "%00";
    return replaceAll(replaceAll(name, "%", "%25"), " ", "%20");
}

std::string unquote(const std::string& text) {
    if (text == "%00") return "";
    return replaceAll(replaceAll(text, "%20", " "), "%25", "%");
}

void write(const IrType& type, std::string& out) {
    auto put = [&](const std::string& text) {
        if (!out.empty()) out.push_back(' ');
        out += text;
    };
    switch (type.kind()) {
        case IrTypeKind::String: put("S"); return;
        case IrTypeKind::Bool: put("B"); return;
        case IrTypeKind::Unit: put("U"); return;
        case IrTypeKind::Nothing: put("N"); return;
        case IrTypeKind::Char: put("C"); return;
        case IrTypeKind::ISize: put("Is"); return;
        case IrTypeKind::USize: put("Us"); return;
        case IrTypeKind::Double: put("D"); return;
        case IrTypeKind::Half: put("H"); return;
        case IrTypeKind::Float: put("F"); return;
        case IrTypeKind::Quad: put("Q"); return;
        case IrTypeKind::Any: put("A"); return;
        // A vector shape is its std.simd name.
        case IrTypeKind::Vector: put("X"); put(irCast<IrTypeVector>(type).name); return;
        case IrTypeKind::Integer: {
            const IrTypeInteger& integer = irCast<IrTypeInteger>(type);
            put(integer.isSigned ? "i" : "u");
            put(str(integer.bits));
            return;
        }
        case IrTypeKind::Array: {
            const IrTypeArray& array = irCast<IrTypeArray>(type);
            put("[");
            write(array.element, out);
            put(array.size ? str((long long)*array.size) : "_");
            return;
        }
        case IrTypeKind::Map: {
            const IrTypeMap& map = irCast<IrTypeMap>(type);
            put("M");
            write(map.key, out);
            write(map.value, out);
            return;
        }
        case IrTypeKind::Set: put("E"); write(irCast<IrTypeSet>(type).element, out); return;
        case IrTypeKind::Task: put("T"); write(irCast<IrTypeTask>(type).result, out); return;
        case IrTypeKind::Nullable: put("?"); write(irCast<IrTypeNullable>(type).inner, out); return;
        case IrTypeKind::Pointer: {
            const IrTypePointer& pointer = irCast<IrTypePointer>(type);
            put(pointer.stored ? (pointer.mutable_ ? "@^" : "@*") : (pointer.mutable_ ? "^" : "*"));
            write(pointer.inner, out);
            if (pointer.stored) write(pointer.stored, out);
            return;
        }
        case IrTypeKind::Tuple: {
            const IrTypeTuple& tuple = irCast<IrTypeTuple>(type);
            put("(");
            put(str((int32_t)tuple.elements.size()));
            put(str((int32_t)tuple.lent.size()));
            for (const auto& [part, kind] : tuple.lent) {
                put(str(part));
                put(kind == RefKind::MUTABLE ? "!" : "&");
            }
            for (const IrType& element : tuple.elements) write(element, out);
            return;
        }
        case IrTypeKind::Variant: {
            const IrTypeVariant& variant = irCast<IrTypeVariant>(type);
            put("V");
            put(str((int32_t)variant.elements.size()));
            for (const IrType& element : variant.elements) write(element, out);
            return;
        }
        case IrTypeKind::Function: {
            const IrTypeFunction& function = irCast<IrTypeFunction>(type);
            put("fn");
            put(enumName(function.kind));
            put(str((function.variadic ? 1 : 0) | (function.isEscaping ? 2 : 0) | (function.isInline ? 4 : 0) | (function.isForeign ? 8 : 0)));
            put(str((int32_t)function.params.size()));
            for (const IrType& param : function.params) write(param, out);
            write(function.ret, out);
            put(str((int32_t)function.receivers.size()));
            for (const IrType& receiver : function.receivers) write(receiver, out);
            put(str((int32_t)function.exclusive.size()));
            for (int32_t index : function.exclusive) put(str(index));
            put(str((int32_t)function.shared.size()));
            for (int32_t index : function.shared) put(str(index));
            return;
        }
        case IrTypeKind::Named: {
            const IrTypeNamed& named = irCast<IrTypeNamed>(type);
            put("@");
            put(quote(named.name));
            put(str((int32_t)named.args.size()));
            for (const IrType& arg : named.args) write(arg, out);
            put(str((int32_t)named.constArgs.size()));
            for (const std::optional<int64_t>& arg : named.constArgs) put(arg ? str((long long)*arg) : "_");
            return;
        }
        case IrTypeKind::None: failCast("IrType");
    }
}

}  // namespace

std::string encode(const IrType& type) {
    std::string out;
    write(type, out);
    return out;
}

IrType decode(Arena& arena, const std::string& text) {
    std::vector<std::string> tokens;
    for (const std::string& token : split(text, " ")) {
        if (!token.empty()) tokens.push_back(token);
    }
    size_t at = 0;
    auto next = [&]() -> std::string {
        if (at >= tokens.size()) failWith(FailureKind::IndexOutOfBounds, "Index " + str((int32_t)at) + " out of bounds for length " + str((int32_t)tokens.size()));
        return tokens[at++];
    };
    std::function<IrType()> read = [&]() -> IrType {
        std::string token = next();
        if (token == "S") return IrTypes::string();
        if (token == "B") return IrTypes::boolean();
        if (token == "U") return IrTypes::unit();
        if (token == "N") return IrTypes::nothing();
        if (token == "C") return IrTypes::charType();
        if (token == "Is") return IrTypes::isize();
        if (token == "Us") return IrTypes::usize();
        if (token == "D") return IrTypes::doubleType();
        if (token == "H") return IrTypes::half();
        if (token == "F") return IrTypes::floatType();
        if (token == "Q") return IrTypes::quad();
        if (token == "A") return IrTypes::any();
        if (token == "X") {
            IrType vector = IrTypes::vectorNamed(next());
            if (!vector) fail("the package interface names an unknown SIMD vector");
            return vector;
        }
        if (token == "i" || token == "u") return IrTypes::integer(arena, parseIntStrict(next(), 10), token == "i");
        if (token == "[") {
            IrType element = read();
            std::string size = next();
            return make(arena, IrTypeArray{element, size == "_" ? std::nullopt : std::optional<int64_t>(parseLongStrict(size, 10))});
        }
        if (token == "M") {
            IrType key = read();
            IrType value = read();
            return make(arena, IrTypeMap{key, value});
        }
        if (token == "E") return make(arena, IrTypeSet{read()});
        if (token == "T") return make(arena, IrTypeTask{read()});
        if (token == "?") return make(arena, IrTypeNullable{read()});
        if (token == "*") return make(arena, IrTypePointer{read(), false});
        if (token == "^") return make(arena, IrTypePointer{read(), true});
        if (token == "@*" || token == "@^") {
            IrType inner = read();
            return make(arena, IrTypePointer{inner, token == "@^", read()});
        }
        if (token == "(" || token == "V") {
            int32_t count = parseIntStrict(next(), 10);
            OrderedMap<int32_t, RefKind> lent;
            if (token == "(") {
                for (int32_t parts = parseIntStrict(next(), 10); parts > 0; parts--) {
                    int32_t part = parseIntStrict(next(), 10);
                    std::string kind = next();
                    if (part < 0 || part >= count || (kind != "!" && kind != "&")) fail("invalid borrowed tuple part");
                    lent.set(part, kind == "!" ? RefKind::MUTABLE : RefKind::BORROWED);
                }
            }
            std::vector<IrType> elements;
            for (int32_t i = 0; i < count; i++) elements.push_back(read());
            if (token == "(") return make(arena, IrTypeTuple{std::move(elements), std::move(lent)});
            return make(arena, IrTypeVariant{std::move(elements)});
        }
        if (token == "fn") {
            std::string kindName = next();
            CallableKind kind;
            if (kindName == "FUNC") kind = CallableKind::FUNC;
            else if (kindName == "TASK") kind = CallableKind::TASK;
            else if (kindName == "REACT") kind = CallableKind::REACT;
            else if (kindName == "REACT_TASK") kind = CallableKind::REACT_TASK;
            else failArgument("unknown callable kind '" + kindName + "' in the package interface");
            int32_t flags = parseIntStrict(next(), 10);
            int32_t paramCount = parseIntStrict(next(), 10);
            std::vector<IrType> params;
            for (int32_t i = 0; i < paramCount; i++) params.push_back(read());
            IrType ret = read();
            int32_t receiverCount = parseIntStrict(next(), 10);
            std::vector<IrType> receivers;
            for (int32_t i = 0; i < receiverCount; i++) receivers.push_back(read());
            int32_t exclusiveCount = parseIntStrict(next(), 10);
            IrTypeFunction function;
            for (int32_t i = 0; i < exclusiveCount; i++) function.exclusive.add(parseIntStrict(next(), 10));
            int32_t sharedCount = parseIntStrict(next(), 10);
            for (int32_t i = 0; i < sharedCount; i++) function.shared.add(parseIntStrict(next(), 10));
            function.params = std::move(params);
            function.ret = ret;
            function.variadic = (flags & 1) != 0;
            function.receivers = std::move(receivers);
            function.kind = kind;
            function.isEscaping = (flags & 2) != 0;
            function.isInline = (flags & 4) != 0;
            function.isForeign = (flags & 8) != 0;
            return make(arena, std::move(function));
        }
        if (token == "@") {
            std::string name = unquote(next());
            int32_t argCount = parseIntStrict(next(), 10);
            std::vector<IrType> args;
            for (int32_t i = 0; i < argCount; i++) args.push_back(read());
            int32_t constCount = parseIntStrict(next(), 10);
            std::vector<std::optional<int64_t>> constArgs;
            for (int32_t i = 0; i < constCount; i++) {
                std::string value = next();
                constArgs.push_back(value == "_" ? std::nullopt : std::optional<int64_t>(parseLongStrict(value, 10)));
            }
            return make(arena, IrTypeNamed{std::move(name), std::move(args), std::move(constArgs)});
        }
        fail("unreadable type in a package interface: '" + token + "'");
    };
    IrType type = read();
    if (at != tokens.size()) fail("unreadable type in a package interface: '" + text + "'");
    return type;
}

}  // namespace IrTypeCodec

}  // namespace azora
