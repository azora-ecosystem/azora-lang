#include "frontend/ast_tree.h"

#include "base/numbers.h"
#include "base/text.h"
#include "frontend/ast_util.h"

namespace azora {

namespace {

const std::string STEP = "    ";

/** The texts of [items] joined by [separator]. */
template <class T, class F>
std::string joined(const std::vector<T>& items, F&& text, const char* separator = ", ") {
    std::string out;
    for (size_t i = 0; i < items.size(); i++) out += (i > 0 ? separator : "") + text(items[i]);
    return out;
}

std::string typeText(const TypeRef& type) { return toString(type); }

std::string annotationText(const TypeAnnotation& type) { return type.isInferred() ? "inferred" : "Explicit(ref=" + toString(type.ref) + ")"; }

std::string declaredType(const TypeRef& type) { return type ? displayName(type) : "inferred"; }

std::string fieldText(const PackField& field) { return field.name + ": " + toString(field.type); }

std::string targetsText(const OrderedSet<DecoTarget>& targets) {
    std::string out;
    for (DecoTarget target : targets) out += (out.empty() ? "" : ", ") + std::string(enumName(target));
    return out;
}

void leavesOf(const ImportSpec& spec, std::vector<const ImportSpec*>& out) {
    if (spec.selector.kind != SelectorKind::Group) {
        out.push_back(&spec);
        return;
    }
    for (const ImportSpec& member : spec.selector.members) leavesOf(member, out);
}

/** Every single import an `import` names, its groups opened. */
std::vector<const ImportSpec*> leavesOf(const TopLevelUseImport& use) {
    std::vector<const ImportSpec*> out;
    for (const ImportSpec& spec : use.specs) leavesOf(spec, out);
    return out;
}

const Annotation* findAnnotation(const std::vector<Annotation>& annotations, std::initializer_list<const char*> names) {
    for (const Annotation& annotation : annotations) {
        for (const char* name : names) {
            if (annotation.name == name) return &annotation;
        }
    }
    return nullptr;
}

/** The text of a string literal, or none for anything else. */
std::optional<std::string> literalText(const Expr& expr) {
    const ExprStringLiteral* literal = as<ExprStringLiteral>(expr);
    return literal ? std::optional<std::string>(literal->value) : std::nullopt;
}

std::optional<std::string> namedText(const Annotation& annotation, const std::string& name) {
    for (const auto& [key, value] : annotation.namedArgs) {
        if (key == name) return literalText(value);
    }
    return std::nullopt;
}

/** A declaration's stability decorators as a suffix: ` [Experimental since=0.1, deprecated (replacement=f)]`. */
std::string stabilityNote(const std::vector<Annotation>& annotations) {
    std::vector<std::string> parts;
    if (const Annotation* a = findAnnotation(annotations, {"Experimental", "Stable"})) {
        std::optional<std::string> since = namedText(*a, "since");
        parts.push_back(a->name + (since ? " since=" + *since : ""));
    }
    if (const Annotation* a = findAnnotation(annotations, {"Since"})) {
        std::optional<std::string> version = a->args.empty() ? std::nullopt : literalText(a->args[0]);
        parts.push_back("since" + (version ? "=" + *version : ""));
    }
    if (const Annotation* a = findAnnotation(annotations, {"Deprecated"})) {
        std::vector<std::string> details;
        if (std::optional<std::string> since = namedText(*a, "since")) details.push_back("since=" + *since);
        if (std::optional<std::string> replacement = namedText(*a, "replacement")) details.push_back("replacement=" + *replacement);
        parts.push_back("deprecated" + (details.empty() ? "" : " (" + join(details, ", ") + ")"));
    }
    return parts.empty() ? "" : " [" + join(parts, ", ") + "]";
}

struct TreeWriter {
    std::string out;

    void line(const std::string& indent, const std::string& text) {
        out += indent;
        out += text;
        out += '\n';
    }

    /** `label:` under a node, then [expr] under the label. */
    void labelled(const std::string& indent, const char* label, const Expr& expr) {
        line(indent + STEP, std::string(label) + ":");
        write(expr, indent + STEP + STEP);
    }

    void labelled(const std::string& indent, const char* label, const std::vector<Stmt>& body) {
        line(indent + STEP, std::string(label) + ":");
        all(body, indent + STEP + STEP);
    }

    void labelled(const std::string& indent, const char* label, const std::vector<TopLevel>& body) {
        line(indent + STEP, std::string(label) + ":");
        all(body, indent + STEP + STEP);
    }

    template <class T>
    void all(const std::vector<T>& items, const std::string& indent) {
        for (const T& item : items) write(item, indent);
    }

    /** A trace's `level:` line, with the level under it when one is written. */
    void level(const std::string& indent, const Expr& level) {
        line(indent + STEP, "level:");
        if (level) write(level, indent + STEP + STEP);
    }

    template <class T>
    void conditional(const std::string& indent, const char* name, const T& node) {
        line(indent, name);
        labelled(indent, "condition", node.condition);
        labelled(indent, "then", node.thenBranch);
        if (node.elseBranch) labelled(indent, "else", *node.elseBranch);
    }

    void write(const TopLevel& item, const std::string& indent);
    void write(const Stmt& stmt, const std::string& indent);
    void write(const Expr& expr, const std::string& indent);
};

void TreeWriter::write(const TopLevel& item, const std::string& indent) {
    switch (item.kind()) {
        case TopLevelKind::None: break;
        case TopLevelKind::Func: {
            const FuncDecl& func = cast<TopLevelFunc>(item).decl;
            line(indent, "FuncDecl(name=" + func.name + ", returnType=" + annotationText(func.returnType) + (func.isInline ? ", inline" : "") + ")" +
                             stabilityNote(func.annotations));
            for (const Param& param : func.params) line(indent + STEP, "Param(name=" + param.name + ", type=" + displayName(param.type) + ")");
            labelled(indent, "body", func.body);
            break;
        }
        case TopLevelKind::VarDecl: {
            const auto& decl = cast<TopLevelVarDecl>(item);
            line(indent, std::string(decl.valueMutable ? "Var" : "Val") + "Decl(name=" + decl.name + ", type=" + declaredType(decl.type) + ")");
            labelled(indent, "init", decl.initializer);
            break;
        }
        case TopLevelKind::FinDecl: {
            const auto& decl = cast<TopLevelFinDecl>(item);
            line(indent, "FinDecl(name=" + decl.name + ", type=" + declaredType(decl.type) + ")");
            labelled(indent, "init", decl.initializer);
            break;
        }
        case TopLevelKind::LetDecl: {
            const auto& decl = cast<TopLevelLetDecl>(item);
            line(indent, "LetDecl(name=" + decl.name + ", type=" + declaredType(decl.type) + ")");
            labelled(indent, "init", decl.initializer);
            break;
        }
        case TopLevelKind::InlineVar: {
            const auto& decl = cast<TopLevelInlineVar>(item);
            line(indent, "InlineVar(name=" + decl.name + ")");
            labelled(indent, "init", decl.initializer);
            break;
        }
        case TopLevelKind::InlineFin: {
            const auto& decl = cast<TopLevelInlineFin>(item);
            line(indent, "InlineFin(name=" + decl.name + ")");
            labelled(indent, "init", decl.initializer);
            break;
        }
        case TopLevelKind::InlineLet: {
            const auto& decl = cast<TopLevelInlineLet>(item);
            line(indent, "InlineLet(name=" + decl.name + ")");
            labelled(indent, "init", decl.initializer);
            break;
        }
        case TopLevelKind::InlineAssignment: {
            const auto& assignment = cast<TopLevelInlineAssignment>(item);
            line(indent, "InlineAssignment(name=" + assignment.name + ")");
            labelled(indent, "value", assignment.value);
            break;
        }
        case TopLevelKind::InlineIf: conditional(indent, "InlineIf", cast<TopLevelInlineIf>(item)); break;
        case TopLevelKind::DeepInlineIf: conditional(indent, "DeepInlineIf", cast<TopLevelDeepInlineIf>(item)); break;
        case TopLevelKind::InlineBlock:
            line(indent, "InlineBlock");
            all(cast<TopLevelInlineBlock>(item).body, indent + STEP);
            break;
        case TopLevelKind::DeepInlineBlock:
            line(indent, "DeepInlineBlock");
            all(cast<TopLevelDeepInlineBlock>(item).body, indent + STEP);
            break;
        case TopLevelKind::Test: {
            const auto& test = cast<TopLevelTest>(item);
            line(indent, "Test(name=\"" + test.name + "\", method=" + enumName(test.method) + ")");
            labelled(indent, "body", test.body);
            break;
        }
        case TopLevelKind::InlineAssert: {
            const auto& assertion = cast<TopLevelInlineAssert>(item);
            line(indent, "InlineAssert");
            labelled(indent, "condition", assertion.condition);
            labelled(indent, "message", assertion.message);
            break;
        }
        case TopLevelKind::InlineTrace: {
            const auto& trace = cast<TopLevelInlineTrace>(item);
            line(indent, "InlineTrace");
            level(indent, trace.level);
            labelled(indent, "message", trace.message);
            break;
        }
        case TopLevelKind::Pack: {
            const auto& pack = cast<TopLevelPack>(item);
            line(indent, "Pack(name=" + pack.name + ", fields=[" + joined(pack.fields, fieldText) + "])" + stabilityNote(pack.annotations));
            break;
        }
        case TopLevelKind::Deco: {
            const auto& deco = cast<TopLevelDeco>(item);
            std::string targets = deco.targets.empty() ? "" : ", targets=[" + targetsText(deco.targets) + "]";
            std::string bindings = joined(deco.bindings, [](const DecoratorBinding& binding) {
                std::string args = binding.trailingTypeArgs.empty() ? "" : "<" + joined(binding.trailingTypeArgs, typeText) + ">";
                return binding.name + args + (binding.targets.empty() ? "" : " for [" + targetsText(binding.targets) + "]");
            });
            if (!deco.bindings.empty()) bindings = ", bindings=[" + bindings + "]";
            line(indent, "Deco(name=" + deco.name + ", fields=[" + joined(deco.fields, fieldText) + "]" + targets + bindings + ")" +
                             stabilityNote(deco.annotations));
            break;
        }
        case TopLevelKind::Enum: {
            const auto& decl = cast<TopLevelEnum>(item);
            line(indent, "Enum(name=" + decl.name + ", variants=[" + join(decl.variants, ", ") + "])");
            break;
        }
        case TopLevelKind::Fail: {
            const auto& decl = cast<TopLevelFail>(item);
            line(indent, "Fail(name=" + decl.name + ", variants=[" + join(decl.variants, ", ") + "])");
            break;
        }
        case TopLevelKind::Impl: {
            const auto& impl = cast<TopLevelImpl>(item);
            std::string trait;
            if (impl.traitName) {
                std::vector<std::string> values(impl.decoratorArgs.size(), "positional");
                for (const auto& [name, _] : impl.decoratorNamedArgs) values.push_back(name);
                trait = " for " + *impl.traitName + (impl.traitArgs.empty() ? "" : "<" + joined(impl.traitArgs, typeText) + ">") +
                        (values.empty() ? "" : "(" + join(values, ", ") + ")");
            }
            line(indent, "Impl(type=" + replaceAll(impl.typeName, ".", "::") + trait + ", methods=[" +
                             joined(impl.methods, [](const FuncDecl& method) { return method.name; }) + "])");
            break;
        }
        case TopLevelKind::Bridge: {
            const auto& bridge = cast<TopLevelBridge>(item);
            line(indent, "Bridge(target=" + bridge.target + ", funcs=[" +
                             joined(bridge.funcs, [](const BridgeSig& sig) { return sig.localName.value_or(sig.name); }) + "], values=[" +
                             joined(bridge.values, [](const BridgeValue& value) { return value.name; }) + "])");
            break;
        }
        case TopLevelKind::Solo: {
            const auto& solo = cast<TopLevelSolo>(item);
            line(indent, "Solo(name=" + solo.name + ", fields=[" + joined(solo.fields, [](const PackField& field) { return field.name; }) +
                             "], methods=[" + joined(solo.methods, [](const FuncDecl& method) { return method.name; }) + "])");
            break;
        }
        case TopLevelKind::Graph: {
            const auto& graph = cast<TopLevelGraph>(item);
            line(indent, "Wrap(name=" + graph.name + ", registrations=[" + joined(graph.registrations, [](const GraphReg& registration) {
                             return registration.typeName + "(" + str(registration.args.size()) + " args)";
                         }) + "])");
            break;
        }
        case TopLevelKind::UseImport:
            line(indent, "UseImport(" + joined(leavesOf(cast<TopLevelUseImport>(item)), [](const ImportSpec* spec) {
                             std::string selected = spec->selector.kind == SelectorKind::All ? spec->path + "::*" : spec->path;
                             return spec->without.empty() ? selected : selected + " without (" + join(spec->without, ", ") + ")";
                         }) + ")");
            break;
        case TopLevelKind::Spec: {
            const auto& spec = cast<TopLevelSpec>(item);
            std::string callback;
            if (spec.callback) {
                callback = ", callback";
                if (spec.callback->requiresParens) {
                    callback += "(" + joined(spec.callback->params, [](const Param& param) { return param.name + ": " + toString(param.type); }) + ")";
                }
                callback += ":" + toString(spec.callback->returnType);
                if (spec.callback->useAsTemplate) callback += " use as \"" + *spec.callback->useAsTemplate + "\"";
            }
            line(indent, "Spec(name=" + spec.name + (spec.typeParams.empty() ? "" : "<" + join(spec.typeParams, ", ") + ">") + ", methods=[" +
                             joined(spec.methods, [](const FuncDecl& method) { return method.name; }) + "]" + callback + ")");
            break;
        }
        case TopLevelKind::TypeAlias: {
            const auto& alias = cast<TopLevelTypeAlias>(item);
            line(indent, "TypeAlias(" + alias.name + " = " + toString(alias.type) + ")");
            break;
        }
        case TopLevelKind::Slot: {
            const auto& slot = cast<TopLevelSlot>(item);
            line(indent, "Slot(name=" + slot.name + ", variants=[" + joined(slot.variants, [](const SlotVariant& variant) {
                             return variant.name + "(" + joined(variant.payloadTypes, typeText, ",") + ")";
                         }) + "])");
            break;
        }
        case TopLevelKind::Meta: {
            const auto& meta = cast<TopLevelMeta>(item);
            line(indent, "Meta(name=" + meta.name + (meta.parameter ? ", parameter=" + *meta.parameter : "") + ", arms=" + str(meta.arms.size()) + ")");
            break;
        }
    }
}

void TreeWriter::write(const Stmt& stmt, const std::string& indent) {
    auto declaration = [&](const std::string& kind, const auto& decl) {
        line(indent, kind + "(name=" + decl.name + ", type=" + annotationText(decl.type) + ")");
        labelled(indent, "init", decl.initializer);
    };
    switch (stmt.kind()) {
        case StmtKind::None: break;
        case StmtKind::Import:
            line(indent, "Import(" + joined(leavesOf(*cast<StmtImport>(stmt).use), [](const ImportSpec* spec) { return spec->path; }) + ")");
            break;
        case StmtKind::VarDecl: {
            const auto& decl = cast<StmtVarDecl>(stmt);
            declaration(decl.late ? "LateDecl" : decl.valueMutable ? "VarDecl" : "ValDecl", decl);
            break;
        }
        case StmtKind::FinDecl: declaration("FinDecl", cast<StmtFinDecl>(stmt)); break;
        case StmtKind::LetDecl: declaration("LetDecl", cast<StmtLetDecl>(stmt)); break;
        case StmtKind::InlineFin: declaration("InlineFin", cast<StmtInlineFin>(stmt)); break;
        case StmtKind::InlineLet: declaration("InlineLet", cast<StmtInlineLet>(stmt)); break;
        case StmtKind::InlineVar: declaration("InlineVar", cast<StmtInlineVar>(stmt)); break;
        case StmtKind::InlineAssignment: {
            const auto& assignment = cast<StmtInlineAssignment>(stmt);
            line(indent, "InlineAssignment(name=" + assignment.name + ")");
            labelled(indent, "value", assignment.value);
            break;
        }
        case StmtKind::Assignment: {
            const auto& assignment = cast<StmtAssignment>(stmt);
            line(indent, "Assignment(name=" + assignment.name + ")");
            labelled(indent, "value", assignment.value);
            break;
        }
        case StmtKind::Return: {
            const auto& returned = cast<StmtReturn>(stmt);
            line(indent, "Return");
            if (returned.value) write(returned.value, indent + STEP);
            break;
        }
        case StmtKind::ExprStmt:
            line(indent, "ExprStmt");
            write(cast<StmtExprStmt>(stmt).expr, indent + STEP);
            break;
        case StmtKind::Scope:
            line(indent, "Scope");
            all(cast<StmtScope>(stmt).body, indent + STEP);
            break;
        case StmtKind::If: conditional(indent, "If", cast<StmtIf>(stmt)); break;
        case StmtKind::InlineIf: conditional(indent, "InlineIf", cast<StmtInlineIf>(stmt)); break;
        case StmtKind::DeepInlineIf: conditional(indent, "DeepInlineIf", cast<StmtDeepInlineIf>(stmt)); break;
        case StmtKind::InlineBlock:
            line(indent, "InlineBlock");
            all(cast<StmtInlineBlock>(stmt).body, indent + STEP);
            break;
        case StmtKind::InlineFor: {
            const auto& loop = cast<StmtInlineFor>(stmt);
            line(indent, "InlineFor " + loop.name + " in " + simpleKindName(loop.iterable));
            all(loop.body, indent + STEP);
            break;
        }
        case StmtKind::DeepInlineBlock:
            line(indent, "DeepInlineBlock");
            all(cast<StmtDeepInlineBlock>(stmt).body, indent + STEP);
            break;
        case StmtKind::NoInline:
            line(indent, "NoInline");
            write(cast<StmtNoInline>(stmt).stmt, indent + STEP);
            break;
        case StmtKind::Assert: {
            const auto& assertion = cast<StmtAssert>(stmt);
            line(indent, "Assert");
            labelled(indent, "condition", assertion.condition);
            labelled(indent, "message", assertion.message);
            break;
        }
        case StmtKind::Trace: {
            const auto& trace = cast<StmtTrace>(stmt);
            line(indent, "Trace");
            level(indent, trace.level);
            labelled(indent, "message", trace.message);
            break;
        }
        case StmtKind::InlineAssert: {
            const auto& assertion = cast<StmtInlineAssert>(stmt);
            line(indent, "InlineAssert");
            labelled(indent, "condition", assertion.condition);
            labelled(indent, "message", assertion.message);
            break;
        }
        case StmtKind::InlineTrace: {
            const auto& trace = cast<StmtInlineTrace>(stmt);
            line(indent, "InlineTrace");
            level(indent, trace.level);
            labelled(indent, "message", trace.message);
            break;
        }
        case StmtKind::While: {
            const auto& loop = cast<StmtWhile>(stmt);
            line(indent, "While");
            labelled(indent, "condition", loop.condition);
            line(indent + STEP, "body:");
            all(loop.body, indent + STEP);
            break;
        }
        case StmtKind::For: {
            const auto& loop = cast<StmtFor>(stmt);
            line(indent, "For(var=" + loop.name + (loop.indexName ? ", index=" + *loop.indexName : "") + ")");
            labelled(indent, "iterable", loop.iterable);
            line(indent + STEP, "body:");
            all(loop.body, indent + STEP);
            break;
        }
        case StmtKind::Loop:
            line(indent, "Loop");
            all(cast<StmtLoop>(stmt).body, indent + STEP);
            break;
        case StmtKind::Break: {
            const auto& exit = cast<StmtBreak>(stmt);
            line(indent, exit.label ? "Break(label=" + *exit.label + ")" : "Break");
            if (exit.value) labelled(indent, "value", exit.value);
            break;
        }
        case StmtKind::Continue: line(indent, "Continue"); break;
        case StmtKind::Exchange: {
            const auto& exchange = cast<StmtExchange>(stmt);
            line(indent, "Exchange");
            write(exchange.left, indent + STEP);
            write(exchange.right, indent + STEP);
            break;
        }
        case StmtKind::IndexAssign: {
            const auto& assignment = cast<StmtIndexAssign>(stmt);
            line(indent, "IndexAssign");
            labelled(indent, "target", assignment.target);
            labelled(indent, "index", assignment.index);
            labelled(indent, "value", assignment.value);
            break;
        }
        case StmtKind::MemberAssign: {
            const auto& assignment = cast<StmtMemberAssign>(stmt);
            line(indent, "MemberAssign(name=" + assignment.name + ")");
            labelled(indent, "target", assignment.target);
            labelled(indent, "value", assignment.value);
            break;
        }
        case StmtKind::DerefAssign: {
            const auto& assignment = cast<StmtDerefAssign>(stmt);
            line(indent, "DerefAssign");
            labelled(indent, "target", assignment.target);
            labelled(indent, "value", assignment.value);
            break;
        }
        case StmtKind::RemDecl: {
            const auto& decl = cast<StmtRemDecl>(stmt);
            line(indent, std::string("ReactiveDecl(kind=") + enumName(decl.kind) + ", name=" + decl.name + ")");
            break;
        }
        case StmtKind::Effect: {
            const auto& effect = cast<StmtEffect>(stmt);
            line(indent, "Effect(deferred=" + str(effect.deferred) + ", dependencies=" +
                             (effect.dependencies ? str(effect.dependencies->size()) : "auto") + ")");
            if (effect.dependencies) all(*effect.dependencies, indent + STEP);
            all(effect.body, indent + STEP);
            break;
        }
        case StmtKind::UsingContext: {
            const auto& use = cast<StmtUsingContext>(stmt);
            line(indent, "UsingContext");
            all(use.values, indent + STEP);
            all(use.body, indent + STEP);
            break;
        }
        case StmtKind::When: {
            const auto& when = cast<StmtWhen>(stmt);
            line(indent, "When");
            labelled(indent, "scrutinee", when.scrutinee);
            for (const WhenBranch& branch : when.branches) {
                line(indent + STEP, "branch(" + str(branch.patterns.size()) + " patterns):");
                all(branch.patterns, indent + STEP + STEP);
                all(branch.body, indent + STEP + STEP);
            }
            if (when.elseBranch) labelled(indent, "else", *when.elseBranch);
            break;
        }
        case StmtKind::Throw:
            line(indent, "Throw");
            write(cast<StmtThrow>(stmt).value, indent + STEP);
            break;
        case StmtKind::Panic: {
            const auto& panic = cast<StmtPanic>(stmt);
            line(indent, "Panic(inline=" + str(panic.inlinePanic) + ")");
            write(panic.message, indent + STEP);
            break;
        }
        case StmtKind::Yield:
            line(indent, "Yield");
            write(cast<StmtYield>(stmt).value, indent + STEP);
            break;
        case StmtKind::Try: {
            const auto& attempt = cast<StmtTry>(stmt);
            line(indent, "Try(catchName=" + attempt.catchName.value_or("null") + ")");
            all(attempt.body, indent + STEP);
            if (attempt.catchBody) all(*attempt.catchBody, indent + STEP);
            break;
        }
        case StmtKind::Defer:
            line(indent, "Defer");
            all(cast<StmtDefer>(stmt).body, indent + STEP);
            break;
    }
}

void TreeWriter::write(const Expr& expr, const std::string& indent) {
    const std::string inner = indent + STEP;
    auto over = [&](const std::string& text, std::initializer_list<Expr> children) {
        line(indent, text);
        for (const Expr& child : children) write(child, inner);
    };
    switch (expr.kind()) {
        case ExprKind::None: break;
        case ExprKind::InferredMember: line(indent, "InferredMember ." + cast<ExprInferredMember>(expr).name); break;
        case ExprKind::MapEntryArg: {
            const auto& entry = cast<ExprMapEntryArg>(expr);
            line(indent, "MapEntryArg");
            write(entry.key, indent + "  ");
            write(entry.value, indent + "  ");
            break;
        }
        case ExprKind::IntLiteral: line(indent, "IntLiteral(" + str((long long)cast<ExprIntLiteral>(expr).value) + ")"); break;
        case ExprKind::DoubleLiteral: line(indent, "DoubleLiteral(" + doubleText(cast<ExprDoubleLiteral>(expr).value) + ")"); break;
        case ExprKind::StringLiteral: line(indent, "StringLiteral(\"" + cast<ExprStringLiteral>(expr).value + "\")"); break;
        case ExprKind::BoolLiteral: line(indent, "BoolLiteral(" + str(cast<ExprBoolLiteral>(expr).value) + ")"); break;
        case ExprKind::CharLiteral: {
            std::string character;
            appendCodePoint(character, (uint32_t)cast<ExprCharLiteral>(expr).value);
            line(indent, "CharLiteral('" + character + "')");
            break;
        }
        case ExprKind::Identifier: line(indent, "Identifier(" + cast<ExprIdentifier>(expr).name + ")"); break;
        case ExprKind::Binary: {
            const auto& binary = cast<ExprBinary>(expr);
            over(std::string("Binary(op=") + tokenTypeName(binary.op) + ")", {binary.left, binary.right});
            break;
        }
        case ExprKind::Unary: {
            const auto& unary = cast<ExprUnary>(expr);
            over(std::string("Unary(op=") + tokenTypeName(unary.op) + ")", {unary.operand});
            break;
        }
        case ExprKind::IncDec: {
            const auto& step = cast<ExprIncDec>(expr);
            over(std::string(step.prefix ? "Prefix" : "Postfix") + "IncDec(op=" + tokenTypeName(step.op) + ")", {step.target});
            break;
        }
        case ExprKind::Call: {
            const auto& call = cast<ExprCall>(expr);
            line(indent, "Call(name=" + call.callee + ")");
            all(call.args, inner);
            break;
        }
        case ExprKind::UpperScopeAccess: {
            const auto& access = cast<ExprUpperScopeAccess>(expr);
            line(indent, "UpperScopeAccess(::" + repeat("_::", access.depth - 1) + access.name + ", depth=" + str(access.depth) + ")");
            break;
        }
        case ExprKind::Grouping: over("Grouping", {cast<ExprGrouping>(expr).expr}); break;
        case ExprKind::Range: {
            const auto& range = cast<ExprRange>(expr);
            over(std::string("Range(") + (range.descending ? ">.." : range.inclusive ? ".." : "..<") + ")", {range.from, range.to});
            break;
        }
        case ExprKind::TupleLit:
            line(indent, "TupleLit");
            all(cast<ExprTupleLit>(expr).elements, inner);
            break;
        case ExprKind::VariantLit:
            line(indent, "VariantLit");
            all(cast<ExprVariantLit>(expr).elements, inner);
            break;
        case ExprKind::TupleAccess: {
            const auto& access = cast<ExprTupleAccess>(expr);
            over("TupleAccess(." + str(access.index) + ")", {access.target});
            break;
        }
        case ExprKind::CatchExpr: {
            const auto& attempt = cast<ExprCatchExpr>(expr);
            over("CatchExpr", {attempt.expr, attempt.fallback});
            break;
        }
        case ExprKind::TryPropagate: over("TryPropagate", {cast<ExprTryPropagate>(expr).expr}); break;
        case ExprKind::Seal: over("Sealed", {cast<ExprSeal>(expr).value}); break;
        case ExprKind::IfExpr: {
            const auto& choice = cast<ExprIfExpr>(expr);
            over("IfExpr", {choice.condition, choice.thenExpr, choice.elseExpr});
            break;
        }
        case ExprKind::Lambda: {
            const auto& lambda = cast<ExprLambda>(expr);
            line(indent, "Lambda(params=[" + joined(lambda.params, [](const Param& param) { return param.name + ": " + toString(param.type); }) + "])");
            all(lambda.body, inner);
            break;
        }
        case ExprKind::NamedArg: {
            const auto& argument = cast<ExprNamedArg>(expr);
            over("NamedArg(" + argument.name + ")", {argument.value});
            break;
        }
        case ExprKind::NullLiteral: line(indent, "NullLiteral"); break;
        case ExprKind::NullCoalesce: {
            const auto& coalesce = cast<ExprNullCoalesce>(expr);
            over("NullCoalesce", {coalesce.left, coalesce.right});
            break;
        }
        case ExprKind::Cast: {
            const auto& conversion = cast<ExprCast>(expr);
            over("Cast(" + toString(conversion.targetType) + ")", {conversion.expr});
            break;
        }
        case ExprKind::InlineForArgs: {
            const auto& loop = cast<ExprInlineForArgs>(expr);
            over("InlineForArgs(" + loop.name + (loop.indexName ? ", index=" + *loop.indexName : "") + ")", {loop.iterable, loop.body});
            break;
        }
        case ExprKind::IsCheck: {
            const auto& check = cast<ExprIsCheck>(expr);
            over("IsCheck(" + check.typeName + ")", {check.expr});
            break;
        }
        case ExprKind::InCheck: {
            const auto& check = cast<ExprInCheck>(expr);
            over(check.negated ? "InCheck(negated)" : "InCheck", {check.value, check.collection});
            break;
        }
        case ExprKind::MapLit:
            line(indent, "MapLit");
            for (const auto& [key, value] : cast<ExprMapLit>(expr).entries) {
                write(key, inner);
                write(value, inner);
            }
            break;
        case ExprKind::SetLiteral:
            line(indent, "SetLiteral");
            all(cast<ExprSetLiteral>(expr).elements, inner);
            break;
        case ExprKind::Alloc: over("Alloc", {cast<ExprAlloc>(expr).value}); break;
        case ExprKind::Deref: over("Deref", {cast<ExprDeref>(expr).target}); break;
        case ExprKind::Isolated: over("Isolated", {cast<ExprIsolated>(expr).value}); break;
        case ExprKind::Await: over("Await", {cast<ExprAwait>(expr).value}); break;
        case ExprKind::Inject: line(indent, "Inject(" + cast<ExprInject>(expr).typeName + ")"); break;
        case ExprKind::Spread: over("Spread", {cast<ExprSpread>(expr).array}); break;
        case ExprKind::SafeMember: {
            const auto& member = cast<ExprSafeMember>(expr);
            over("SafeMember(" + member.name + ")", {member.target});
            break;
        }
        case ExprKind::ArrayLiteral:
            line(indent, "ArrayLiteral");
            all(cast<ExprArrayLiteral>(expr).elements, inner);
            break;
        case ExprKind::Index: {
            const auto& index = cast<ExprIndex>(expr);
            line(indent, "Index");
            labelled(indent, "target", index.target);
            labelled(indent, "index", index.index);
            break;
        }
        case ExprKind::Member: {
            const auto& member = cast<ExprMember>(expr);
            over("Member(name=" + member.name + ")", {member.target});
            break;
        }
        case ExprKind::MethodCall: {
            const auto& call = cast<ExprMethodCall>(expr);
            line(indent, "MethodCall(name=" + call.name + ")");
            labelled(indent, "target", call.target);
            all(call.args, inner);
            break;
        }
        case ExprKind::MetaInvoke: {
            const auto& macro = cast<ExprMetaInvoke>(expr);
            line(indent, "MetaInvoke(name=" + macro.name + ")");
            all(macro.args, inner);
            break;
        }
        case ExprKind::Slice: {
            const auto& slice = cast<ExprSlice>(expr);
            over("Slice", {slice.target});
            if (slice.start) write(slice.start, inner + "start:");
            if (slice.stop) write(slice.stop, inner + "stop:");
            if (slice.step) write(slice.step, inner + "step:");
            break;
        }
        case ExprKind::StringTemplate:
            line(indent, "StringTemplate");
            for (const StringTemplatePart& part : cast<ExprStringTemplate>(expr).parts) {
                if (part.isLiteral) {
                    line(inner, "Literal(\"" + part.text + "\")");
                } else {
                    labelled(indent, "Expr", part.expr);
                }
            }
            break;
    }
}

}  // namespace

std::string dumpTree(const Program& program) {
    TreeWriter tree;
    tree.line("", "Program");
    if (program.moduleName) tree.line(STEP, "module: " + *program.moduleName);
    for (const TypeFunctionDecl& function : program.typeFunctions) {
        std::string params =
            joined(function.params, [](const TypeFunctionParam& param) { return param.name + ": " + (param.variadic ? "..." : "") + "Type"; });
        std::string constraint;
        if (function.minVariadicLength) {
            constraint = " where " + variadicParamOf(function).value_or("null") + ".length >= " + str(*function.minVariadicLength);
        }
        tree.line(STEP, "TypeFunction(name=" + function.name + ", params=[" + params + "]" + constraint + ")");
    }
    tree.all(program.items, STEP);
    return trimEnd(tree.out);
}

}  // namespace azora
