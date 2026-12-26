#include "semantic/definitions.h"

#include "frontend/ast_rewriter.h"

#include <algorithm>
#include <functional>
#include <unordered_map>
#include <unordered_set>

namespace azora {

std::string builderOf(const std::string& name, ProviderLifetime lifetime) {
    switch (lifetime) {
        case ProviderLifetime::SOLO: return "__singleton_" + name;
        case ProviderLifetime::FACTORY: return "__factory_" + name;
        case ProviderLifetime::SCOPED: return "__scoped_" + name;
    }
    return "";
}

const std::vector<Definition>& Definitions::of(const std::string& name) const {
    static const std::vector<Definition> none;
    const std::vector<Definition>* found = byName.get(name);
    return found ? *found : none;
}

const Definition* Definitions::only(const std::string& name) const {
    const std::vector<Definition>& found = of(name);
    return found.size() == 1 ? &found.front() : nullptr;
}

namespace {

TopLevel buildingFunction(Arena& arena, const std::string& name, const TypeRef& answers, const Expr& value, int32_t line) {
    FuncDecl decl;
    decl.name = name;
    decl.returnType = explicitType(answers);
    decl.body = {make(arena, StmtReturn{value, line})};
    decl.line = line;
    return make(arena, TopLevelFunc{std::move(decl)});
}

}  // namespace

Program Definitions::expand(Arena& arena, const Program& program, Definitions& out) {
    out = {};
    std::unordered_set<std::string> entered;
    bool any = false;
    for (const TopLevel& item : program.items) {
        any = any || is<TopLevelSolo>(item);
        const TopLevelGraph* graph = as<TopLevelGraph>(item);
        if (!graph) continue;
        any = true;
        for (const GraphReg& entry : graph->registrations) entered.insert(entry.typeName);
    }
    if (!any) return program;

    Program expanded = program;
    auto type = [&](const std::string& name) -> TypeRef { return make(arena, TypeRefNamed{name}); };
    auto define = [&](const std::string& name, Definition definition) {
        std::vector<Definition>& known = out.byName.getOrPut(name, {});
        // Which of several one name means is not for `inject` to choose, so each only has to be right by itself.
        definition.builder = known.empty() ? builderOf(name, definition.lifetime)
                                           : "__defined_" + name + "_" + std::to_string(known.size());
        known.push_back(definition);
        return known.back();
    };
    for (const TopLevel& item : program.items) {
        const TopLevelSolo* solo = as<TopLevelSolo>(item);
        // How a graph builds it is how it is built.
        if (!solo || entered.count(solo->name)) continue;
        Definition definition{solo->name, "", ProviderLifetime::SOLO, solo->line, ""};
        for (const PackField& field : solo->fields) {
            if (!field.default_) definition.missing.push_back(field.name);
        }
        Definition known = define(solo->name, definition);
        if (!known.missing.empty()) continue;
        Expr value = make(arena, ExprCall{solo->name, {}, solo->line, solo->column});
        expanded.items.push_back(buildingFunction(arena, known.builder, type(solo->name), value, solo->line));
    }
    for (const TopLevel& item : program.items) {
        const TopLevelGraph* graph = as<TopLevelGraph>(item);
        if (!graph) continue;
        for (const GraphReg& entry : graph->registrations) {
            Definition definition{entry.typeName, graph->name, entry.lifetime, entry.line, ""};
            Definition known = define(entry.typeName, definition);
            Expr value = make(arena, ExprCall{entry.typeName, entry.args, entry.line, entry.column});
            expanded.items.push_back(buildingFunction(arena, known.builder, type(entry.typeName), value, entry.line));
            for (const std::string& spec : entry.bindSpecs) {
                Definition bound = define(spec, definition);
                // The one instance there is, or a value of its own each time.
                Expr built = make(arena, ExprInject{entry.typeName, entry.line, entry.column});
                bool shared = entry.lifetime == ProviderLifetime::SOLO && known.builder == builderOf(entry.typeName, entry.lifetime);
                TypeRef answers = shared ? TypeRef(make(arena, TypeRefReference{RefKind::MUTABLE, type(spec)})) : type(spec);
                if (!shared) built = make(arena, ExprCall{known.builder, {}, entry.line, entry.column});
                expanded.items.push_back(buildingFunction(arena, bound.builder, answers, built, entry.line));
            }
        }
    }
    return expanded;
}

namespace {

/** Walks what building a value evaluates, and says which names it injects. */
struct Injected {
    Arena& arena;
    std::unordered_map<std::string, std::vector<std::pair<std::string, Expr>>> defaults;
    std::unordered_set<std::string> inside;
    OrderedSet<std::string> names;

    Injected(Arena& arena, const Program& program) : arena(arena) {
        auto keep = [&](const std::string& name, const std::vector<PackField>& fields) {
            for (const PackField& field : fields) defaults[name].emplace_back(field.name, field.default_);
        };
        for (const TopLevel& item : program.items) {
            if (const TopLevelPack* pack = as<TopLevelPack>(item)) keep(pack->name, pack->fields);
            else if (const TopLevelSolo* solo = as<TopLevelSolo>(item)) keep(solo->name, solo->fields);
        }
    }

    void walk(const Expr& value) {
        if (!value) return;
        AstRewriter visit(arena);
        visit.onExpr = [&](AstRewriter& self, const Expr& e) -> Expr {
            if (const ExprInject* inject = as<ExprInject>(e)) {
                names.add(inject->typeName);
                return e;
            }
            // What a function value does happens when it is called.
            if (is<ExprLambda>(e)) return e;
            if (const ExprCall* call = as<ExprCall>(e)) built(call->callee, call->args);
            return self.baseExpr(e);
        };
        visit.expr(value);
    }

    /** A construction of [pack] evaluates the default of each field [args] leaves out. */
    void built(const std::string& pack, const std::vector<Expr>& args) {
        auto fields = defaults.find(pack);
        if (fields == defaults.end() || !inside.insert(pack).second) return;
        std::unordered_set<std::string> given;
        size_t positional = 0;
        for (const Expr& arg : args) {
            if (const ExprNamedArg* named = as<ExprNamedArg>(arg)) given.insert(named->name);
            else positional++;
        }
        for (size_t i = positional; i < fields->second.size(); i++) {
            const auto& [name, value] = fields->second[i];
            if (!given.count(name)) walk(value);
        }
        inside.erase(pack);
    }
};

}  // namespace

std::vector<std::string> Definitions::cycles(Arena& arena, const Program& program) const {
    struct Node {
        int32_t line = 0;
        std::vector<std::string> needs;
    };
    OrderedMap<std::string, Node> nodes;
    Injected injected(arena, program);
    auto enter = [&](const std::string& type, int32_t line, const std::vector<Expr>& args) {
        const Definition* definition = only(type);
        if (!definition) return;
        injected.names = {};
        injected.built(type, args);
        for (const Expr& arg : args) injected.walk(arg);
        Node node{line, {}};
        for (const std::string& name : injected.names.items) {
            if (const Definition* needed = only(name)) node.needs.push_back(needed->type);
        }
        nodes.set(type, std::move(node));
    };
    for (const TopLevel& item : program.items) {
        if (const TopLevelSolo* solo = as<TopLevelSolo>(item)) {
            const Definition* definition = only(solo->name);
            if (definition && definition->graph.empty()) enter(solo->name, solo->line, {});
        } else if (const TopLevelGraph* graph = as<TopLevelGraph>(item)) {
            for (const GraphReg& entry : graph->registrations) enter(entry.typeName, entry.line, entry.args);
        }
    }

    std::vector<std::string> messages;
    std::unordered_set<std::string> done;
    std::vector<std::string> path;
    std::function<void(const std::string&)> visit = [&](const std::string& type) {
        auto at = std::find(path.begin(), path.end(), type);
        if (at != path.end()) {
            std::string chain;
            for (auto step = at + 1; step != path.end(); step++) chain += (chain.empty() ? "it injects '" : ", which injects '") + *step + "'";
            chain += chain.empty() ? "it injects itself" : ", which injects '" + type + "'";
            messages.push_back("line " + std::to_string(nodes.get(type)->line) + ": '" + type + "' cannot be built: " + chain);
            return;
        }
        const Node* node = nodes.get(type);
        if (!node || done.count(type)) return;
        path.push_back(type);
        for (const std::string& needed : node->needs) visit(needed);
        path.pop_back();
        done.insert(type);
    };
    for (const auto& [type, node] : nodes) visit(type);
    return messages;
}

}  // namespace azora
