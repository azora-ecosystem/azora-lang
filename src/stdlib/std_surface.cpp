#include "stdlib/std_surface.h"

#include "base/numbers.h"
#include "base/text.h"
#include "frontend/ast_util.h"
#include "frontend/lexer.h"
#include "frontend/parser.h"
#include "ir/mangling.h"
#include "semantic/stability.h"

#include <algorithm>
#include <functional>

namespace azora {

namespace StdSurface {

const char* const HEADER = R"(# The stable surface of Azora's standard library (STABILITY_DIP §2).
#
# Every declaration visible outside its module and not @Experimental, with its
# signature. Generated from std/ by a unit test of the compiler; do not edit
# by hand. Regenerate after an intended change, from the repository root:
#   make unit; AZORA_REGENERATE_SURFACE=1 build/release/unit-tests theCheckedInListingIsWhatStdDeclares
)";

namespace {

const char* const ELLIPSIS = "…";

/** The texts of [items] joined by `, ` between [prefix] and [postfix]. */
template <class T, class F>
std::string joined(const std::vector<T>& items, F&& text, const char* prefix = "", const char* postfix = "") {
    std::string out = prefix;
    for (size_t i = 0; i < items.size(); i++) out += (i > 0 ? ", " : "") + text(items[i]);
    return out + postfix;
}

/** [symbol]'s own name, after its scopes. */
std::string tailOf(const std::string& symbol) { return substringAfterLast(sourceSymbol(symbol), "::"); }

void forEachDeclaration(const std::vector<TopLevel>& items, const std::function<void(const TopLevel&)>& action) {
    for (const TopLevel& item : items) {
        if (const auto* block = as<TopLevelInlineBlock>(item)) {
            forEachDeclaration(block->body, action);
        } else if (const auto* block = as<TopLevelDeepInlineBlock>(item)) {
            forEachDeclaration(block->body, action);
        } else if (const auto* branch = as<TopLevelInlineIf>(item)) {
            forEachDeclaration(branch->thenBranch, action);
            if (branch->elseBranch) forEachDeclaration(*branch->elseBranch, action);
        } else if (const auto* branch = as<TopLevelDeepInlineIf>(item)) {
            forEachDeclaration(branch->thenBranch, action);
            if (branch->elseBranch) forEachDeclaration(*branch->elseBranch, action);
        } else {
            action(item);
        }
    }
}

/** The name of a type or spec declaration and its annotations, or none for anything else. */
std::optional<std::pair<std::string, const std::vector<Annotation>*>> namedType(const TopLevel& item) {
    auto found = [](const auto& decl) { return std::pair<std::string, const std::vector<Annotation>*>{decl.name, &decl.annotations}; };
    if (const auto* decl = as<TopLevelPack>(item)) return found(*decl);
    if (const auto* decl = as<TopLevelEnum>(item)) return found(*decl);
    if (const auto* decl = as<TopLevelFail>(item)) return found(*decl);
    if (const auto* decl = as<TopLevelSpec>(item)) return found(*decl);
    if (const auto* decl = as<TopLevelSlot>(item)) return found(*decl);
    if (const auto* decl = as<TopLevelSolo>(item)) return found(*decl);
    if (const auto* decl = as<TopLevelTypeAlias>(item)) return found(*decl);
    return std::nullopt;
}

std::optional<std::string> declaredName(const TopLevel& item) {
    if (auto named = namedType(item)) return named->first;
    if (const auto* decl = as<TopLevelFunc>(item)) return decl->decl.name;
    if (const auto* decl = as<TopLevelFinDecl>(item)) return decl->name;
    if (const auto* decl = as<TopLevelVarDecl>(item)) return decl->name;
    if (const auto* decl = as<TopLevelLetDecl>(item)) return decl->name;
    if (const auto* decl = as<TopLevelDeco>(item)) return decl->name;
    return std::nullopt;
}

/** Visible outside its module: neither `_private`, compiler-internal `__name`, nor narrowed. */
bool visible(const std::string& name, const Visibility& visibility = Visibility{}) {
    std::string tail = substringAfterLast(name, "__");
    if (tail.empty()) tail = name;
    return !startsWith(name, "_") && !startsWith(tail, "_") && visibility.reach == Reach::PUBLIC;
}

bool stable(const std::vector<Annotation>& annotations) { return !StabilityMarks::declares(annotations, StabilityKind::EXPERIMENTAL); }

std::string typeParams(const std::vector<std::string>& names) { return names.empty() ? "" : "<" + join(names, ", ") + ">"; }

/** A declaration's stability decorators, as written, other than the `@Experimental` it cannot have here. */
std::string marks(const std::vector<Annotation>& annotations) {
    std::string out;
    for (const Annotation& annotation : annotations) {
        if (annotation.name != StabilityMarks::STABLE && annotation.name != StabilityMarks::SINCE && annotation.name != StabilityMarks::DEPRECATED) {
            continue;
        }
        std::vector<std::string> args;
        for (const Expr& arg : annotation.args) args.push_back(expr(arg));
        for (const auto& [name, value] : annotation.namedArgs) args.push_back(name + ": " + expr(value));
        out += (out.empty() ? "  @" : " @") + annotation.name + (args.empty() ? "" : "(" + join(args, ", ") + ")");
    }
    return out;
}

/** The annotations of an enum's or error's case [index]; a case may have none recorded. */
const std::vector<Annotation>& caseAnnotations(const std::vector<std::vector<Annotation>>& all, size_t index) {
    static const std::vector<Annotation> none;
    return index < all.size() ? all[index] : none;
}

/** The listed lines of one module. */
struct Module {
    explicit Module(const OrderedSet<std::string>& experimentalTypes) : experimentalTypes(experimentalTypes) {
        for (const std::string& type : experimentalTypes) experimentalTails.add(tailOf(type));
    }

    const OrderedSet<std::string>& experimentalTypes;
    OrderedSet<std::string> experimentalTails;
    std::vector<std::string> out;
    std::vector<std::string> contradictions;
    /** The declarations named by the types of the line being written. */
    OrderedSet<std::string> mentioned;
    OrderedSet<std::string> liftedWithImpl;
    OrderedSet<std::string> hiddenByTests;

    const std::vector<std::string>& lines(const Program& program) {
        if (program.moduleVisibility == ModuleVisibility::CONFINED) return out;
        for (const auto& [name, _] : program.testScopeMembers) hiddenByTests.add(name);
        // A receiver-free member of a spec implementation is kept in the impl
        // and also lifted to its type; it is listed once, with the impl.
        forEachDeclaration(program.items, [&](const TopLevel& item) {
            const auto* impl = as<TopLevelImpl>(item);
            if (!impl || !impl->traitName) return;
            for (const FuncDecl& method : impl->methods) {
                if (!method.declaresReceiver) liftedWithImpl.add(impl->typeName + "__" + method.name);
            }
        });
        forEachDeclaration(program.items, [&](const TopLevel& item) {
            std::optional<std::string> name = declaredName(item);
            if (!name || !hiddenByTests.contains(*name)) declaration(item);
        });
        return out;
    }

    void emit(const std::string& text, const std::vector<Annotation>& annotations) { line(text + marks(annotations)); }

    /** A listed line: a stable declaration that names an experimental type is a contradiction. */
    void line(const std::string& text) {
        out.push_back(text);
        std::vector<std::string> named;
        for (const std::string& name : mentioned) {
            if (experimentalTails.contains(name)) named.push_back(name);
        }
        if (!named.empty()) {
            std::sort(named.begin(), named.end(), [](const std::string& a, const std::string& b) { return compareUtf16(a, b) < 0; });
            contradictions.push_back(trim(text) + " - names experimental " + joined(named, [](const std::string& name) { return "'" + name + "'"; }));
        }
        mentioned = {};
    }

    /** A type as written, noting the declarations it names. */
    std::string t(const TypeRef& ref) {
        names(ref);
        return type(ref);
    }

    void names(const std::vector<TypeRef>& refs) {
        for (const TypeRef& ref : refs) names(ref);
    }

    void names(const TypeRef& ref) {
        switch (ref.kind()) {
            case TypeRefKind::None: break;
            case TypeRefKind::Named:
                mentioned.add(tailOf(cast<TypeRefNamed>(ref).name));
                names(cast<TypeRefNamed>(ref).args);
                break;
            case TypeRefKind::Array: names(cast<TypeRefArray>(ref).element); break;
            case TypeRefKind::Map:
                names(cast<TypeRefMap>(ref).key);
                names(cast<TypeRefMap>(ref).value);
                break;
            case TypeRefKind::Set: names(cast<TypeRefSet>(ref).element); break;
            case TypeRefKind::Function:
                names(cast<TypeRefFunction>(ref).receivers);
                names(cast<TypeRefFunction>(ref).params);
                names(cast<TypeRefFunction>(ref).ret);
                break;
            case TypeRefKind::Tuple: names(cast<TypeRefTuple>(ref).elements); break;
            case TypeRefKind::Nullable: names(cast<TypeRefNullable>(ref).inner); break;
            case TypeRefKind::Failable:
                names(cast<TypeRefFailable>(ref).ok);
                for (const std::string& set : cast<TypeRefFailable>(ref).errSets) mentioned.add(tailOf(set));
                break;
            case TypeRefKind::Pointer: names(cast<TypeRefPointer>(ref).inner); break;
            case TypeRefKind::Reference: names(cast<TypeRefReference>(ref).inner); break;
            case TypeRefKind::Const: break;
        }
    }

    std::string typeList(const std::vector<TypeRef>& refs, const char* prefix, const char* postfix) {
        return joined(refs, [this](const TypeRef& ref) { return t(ref); }, prefix, postfix);
    }

    void declaration(const TopLevel& item) {
        switch (item.kind()) {
            case TopLevelKind::Func: {
                const FuncDecl& decl = cast<TopLevelFunc>(item).decl;
                if (!visible(decl.name, decl.visibility) || !stable(decl.annotations)) return;
                if (liftedWithImpl.contains(decl.name)) return;
                // A member lifted out of its type keeps that type's fate.
                std::string owner = contains(decl.name, "__") ? substringBeforeLast(decl.name, "__") : "";
                if (!owner.empty() && experimentalTypes.contains(owner)) return;
                emit(function(decl, sourceSymbol(decl.name)), decl.annotations);
                break;
            }
            case TopLevelKind::FinDecl: value("fin", cast<TopLevelFinDecl>(item)); break;
            case TopLevelKind::VarDecl: value(cast<TopLevelVarDecl>(item).valueMutable ? "var" : "val", cast<TopLevelVarDecl>(item)); break;
            case TopLevelKind::LetDecl: value("let", cast<TopLevelLetDecl>(item)); break;
            case TopLevelKind::Bridge: bridge(cast<TopLevelBridge>(item)); break;
            case TopLevelKind::Pack: pack(cast<TopLevelPack>(item)); break;
            case TopLevelKind::Solo: {
                const auto& solo = cast<TopLevelSolo>(item);
                if (!visible(solo.name, solo.visibility) || !stable(solo.annotations)) return;
                emit("solo pack " + sourceSymbol(solo.name), solo.annotations);
                for (const PackField& field : solo.fields) {
                    if (!visible(field.name, field.visibility) || !stable(field.annotations)) continue;
                    line(std::string("  ") + (field.mutable_ ? "var" : "fin") + " " + field.name + ": " + t(field.type) + marks(field.annotations));
                }
                for (const FuncDecl& method : solo.methods) member(method);
                break;
            }
            case TopLevelKind::Enum: {
                const auto& decl = cast<TopLevelEnum>(item);
                if (!visible(decl.name) || !stable(decl.annotations)) return;
                std::vector<std::string> cases;
                for (size_t i = 0; i < decl.variants.size(); i++) {
                    const std::vector<Annotation>& annotations = caseAnnotations(decl.variantAnnotations, i);
                    if (stable(annotations)) cases.push_back(decl.variants[i] + marks(annotations));
                }
                emit("enum " + sourceSymbol(decl.name) + typeParams(decl.typeParams) + " { " + join(cases, ", ") + " }", decl.annotations);
                break;
            }
            case TopLevelKind::Fail: {
                const auto& decl = cast<TopLevelFail>(item);
                if (!visible(decl.name) || !stable(decl.annotations)) return;
                std::vector<std::string> cases;
                for (size_t i = 0; i < decl.variants.size(); i++) {
                    const std::vector<Annotation>& annotations = caseAnnotations(decl.variantAnnotations, i);
                    if (!stable(annotations)) continue;
                    bool payload = i < decl.variantPayloads.size() && !decl.variantPayloads[i].empty();
                    cases.push_back(decl.variants[i] + (payload ? typeList(decl.variantPayloads[i], "(", ")") : "") + marks(annotations));
                }
                emit("error " + sourceSymbol(decl.name) + typeParams(decl.typeParams) + " { " + join(cases, ", ") + " }", decl.annotations);
                break;
            }
            case TopLevelKind::Slot: {
                const auto& decl = cast<TopLevelSlot>(item);
                if (!visible(decl.name) || !stable(decl.annotations)) return;
                std::string cases = joined(decl.variants, [this](const SlotVariant& variant) {
                    return variant.name + (variant.payloadTypes.empty() ? "" : typeList(variant.payloadTypes, "(", ")"));
                });
                emit((decl.isError ? "variant error " : "variant enum ") + sourceSymbol(decl.name) + typeParams(decl.typeParams) + " { " + cases + " }",
                     decl.annotations);
                break;
            }
            case TopLevelKind::TypeAlias: {
                const auto& decl = cast<TopLevelTypeAlias>(item);
                if (!visible(decl.name) || !stable(decl.annotations)) return;
                emit("typealias " + sourceSymbol(decl.name) + typeParams(decl.typeParams) + " = " + t(decl.type), decl.annotations);
                break;
            }
            case TopLevelKind::Deco: {
                const auto& decl = cast<TopLevelDeco>(item);
                if (!visible(decl.name) || !stable(decl.annotations)) return;
                std::vector<std::string> fields;
                for (const PackField& field : decl.fields) {
                    if (visible(field.name, field.visibility)) fields.push_back(field.name + ": " + t(field.type));
                }
                emit((decl.isBridge ? "bridge annot @" : "annot @") + sourceSymbol(decl.name) + (fields.empty() ? "" : " { " + join(fields, ", ") + " }"),
                     decl.annotations);
                break;
            }
            case TopLevelKind::Spec: {
                const auto& spec = cast<TopLevelSpec>(item);
                if (!visible(spec.name) || !stable(spec.annotations)) return;
                const char* kind = spec.isBridge ? "bridge spec " : spec.isDirect ? "direct spec " : "spec ";
                std::vector<TypeRef> parents = spec.parents;
                parents.insert(parents.end(), spec.requires_.begin(), spec.requires_.end());
                emit(kind + sourceSymbol(spec.name) + typeParams(spec.typeParams) + (parents.empty() ? "" : typeList(parents, " : ", "")),
                     spec.annotations);
                for (const FuncDecl& method : spec.methods) member(method);
                break;
            }
            case TopLevelKind::Impl: impl(cast<TopLevelImpl>(item)); break;
            default: break;
        }
    }

    void bridge(const TopLevelBridge& bridge) {
        if (!stable(bridge.annotations)) return;
        for (const BridgeSig& sig : bridge.funcs) {
            std::string name = sig.localName.value_or(sig.name);
            if (!visible(name)) continue;
            std::string text = "bridge func" + typeParams(sig.typeParams) + " " + sourceSymbol(name) + params(sig.params);
            emit(text + ": " + t(sig.returnType), bridge.annotations);
        }
        for (const BridgeValue& value : bridge.values) {
            if (!visible(value.name)) continue;
            const char* keyword = value.mutable_ ? "var" : value.isLet ? "let" : "fin";
            emit(std::string("bridge ") + keyword + " " + sourceSymbol(value.name) + ": " + t(value.type), bridge.annotations);
        }
    }

    void pack(const TopLevelPack& pack) {
        if (!visible(pack.name, pack.visibility) || !stable(pack.annotations)) return;
        const char* kind = pack.isUnion ? "union " : pack.isBridge ? "bridge pack " : "pack ";
        emit(kind + sourceSymbol(pack.name) + typeParams(pack.typeParams), pack.annotations);
        for (const PackField& field : pack.fields) {
            if (!visible(field.name, field.visibility) || !stable(field.annotations)) continue;
            line(std::string("  ") + (field.mutable_ ? "var" : "fin") + " " + field.name + ": " + t(field.type) +
                 (field.default_ ? " = " + expr(field.default_) : "") + marks(field.annotations));
        }
    }

    void impl(const TopLevelImpl& impl) {
        if (!stable(impl.annotations)) return;
        // `derive D for Pack::field` / `Pack::*` targets a member; the pack
        // decides whether it is part of the surface.
        std::string target = substringBefore(impl.typeName, ".");
        if (experimentalTypes.contains(target) || (impl.traitName && experimentalTypes.contains(*impl.traitName))) return;
        if (!visible(target) || hiddenByTests.contains(target)) return;
        std::vector<const FuncDecl*> members;
        for (const FuncDecl& method : impl.methods) {
            if (visible(method.name, method.visibility) && stable(method.annotations)) members.push_back(&method);
        }
        std::string head = "impl ";
        if (impl.traitName) {
            head += sourceSymbol(*impl.traitName);
            if (!impl.traitArgs.empty()) head += typeList(impl.traitArgs, "<", ">");
            head += " for ";
        }
        head += sourceSymbol(impl.typeName) + typeParams(impl.typeParams);
        // A conformance is part of the surface even with no member of its own:
        // `impl Hash for Int` is what lets an `Int` key a map.
        if (members.empty() && !impl.traitName) return;
        emit(head, impl.annotations);
        for (const FuncDecl* method : members) member(*method);
    }

    template <class Decl>
    void value(const char* keyword, const Decl& decl) {
        if (!visible(decl.name, decl.visibility) || !stable(decl.annotations)) return;
        emit(std::string(keyword) + " " + sourceSymbol(decl.name) + (decl.type ? ": " + t(decl.type) : ""), decl.annotations);
    }

    void member(const FuncDecl& decl) {
        if (!visible(decl.name, decl.visibility) || !stable(decl.annotations)) return;
        line("  " + function(decl, decl.name, true) + marks(decl.annotations));
    }

    std::string function(const FuncDecl& decl, const std::string& name, bool isMember = false) {
        std::string out;
        if (decl.isDeepInline) {
            out += "deepinline ";
        } else if (decl.isInline) {
            out += "inline ";
        }
        if (decl.isReactive) out += "react ";
        if (decl.isTask) out += "async ";
        if (decl.isUnsafe) out += "unsafe ";
        bool property = decl.memberCallStyle == MemberCallStyle::PROPERTY || decl.memberCallStyle == MemberCallStyle::STATIC_PROPERTY;
        bool lifecycle = decl.name == "ctor" || decl.name == "dtor";
        out += lifecycle ? decl.name : property ? "prop" : "func";
        out += typeParams(decl.typeParams) + " ";
        if (lifecycle) {
            // `ctor .(…)` / `dtor .()`: the receiver is the value being built or
            // destroyed, written without a borrow.
            out += "." + params(decl.params);
        } else {
            if (isMember && decl.declaresReceiver) out += std::string(sigil(decl.receiverModifier)) + ".";
            out += name;
            if (!property) out += params(decl.params);
        }
        if (decl.returnType.isExplicit()) out += ": " + t(decl.returnType.ref);
        if (decl.whereClause) out += " where " + expr(decl.whereClause);
        return out;
    }

    std::string params(const std::vector<Param>& list) {
        return joined(list, [this](const Param& p) { return param(p); }, "(", ")");
    }

    std::string param(const Param& p) {
        std::string out = std::string(p.variadic ? "..." : "") + p.name + ": " + (p.returnsOwnership ? "lend " : "") + t(p.type);
        if (!is<TypeRefReference>(p.type)) out += sigil(p.modifier);
        if (p.defaultValue) out += " = " + expr(p.defaultValue);
        return out;
    }
};

/** How a binary or prefix operator is written, or none for a token that is not one here. */
std::optional<std::string> symbol(TokenType op) {
    switch (op) {
        case TokenType::PLUS: return "+";
        case TokenType::MINUS: return "-";
        case TokenType::STAR: return "*";
        case TokenType::SLASH: return "/";
        case TokenType::PERCENT: return "%";
        case TokenType::EQUAL_EQUAL: return "==";
        case TokenType::BANG_EQUAL: return "!=";
        case TokenType::LESS: return "<";
        case TokenType::LESS_EQUAL: return "<=";
        case TokenType::GREATER: return ">";
        case TokenType::GREATER_EQUAL: return ">=";
        case TokenType::BANG: return "!";
        case TokenType::COLON: return ":";
        case TokenType::SHIFT_LEFT: return "<<";
        case TokenType::SHIFT_RIGHT: return ">>";
        case TokenType::SHIFT_RIGHT_UNSIGNED: return ">>>";
        case TokenType::AMP: return "&";
        case TokenType::PIPE: return "|";
        case TokenType::CARET: return "^";
        case TokenType::TILDE: return "~";
        default: return std::nullopt;
    }
}

std::string written(const Expr& e);

std::string writtenList(const std::vector<Expr>& items, const char* prefix, const char* postfix) { return joined(items, written, prefix, postfix); }

std::string written(const Expr& e) {
    switch (e.kind()) {
        case ExprKind::IntLiteral: return cast<ExprIntLiteral>(e).text.value_or(str((long long)cast<ExprIntLiteral>(e).value));
        case ExprKind::DoubleLiteral: return cast<ExprDoubleLiteral>(e).text.value_or(doubleText(cast<ExprDoubleLiteral>(e).value));
        case ExprKind::BoolLiteral: return str(cast<ExprBoolLiteral>(e).value);
        case ExprKind::StringLiteral:
            return "\"" + replaceAll(replaceAll(replaceAll(cast<ExprStringLiteral>(e).value, "\\", "\\\\"), "\"", "\\\""), "\n", "\\n") + "\"";
        case ExprKind::CharLiteral: {
            int32_t value = cast<ExprCharLiteral>(e).value;
            return "'" + (value >= 32 && value <= 126 ? std::string(1, (char)value) : "\\u{" + toStringRadix(value, 16) + "}") + "'";
        }
        case ExprKind::NullLiteral: return "null";
        case ExprKind::Identifier: return sourceSymbol(cast<ExprIdentifier>(e).name);
        case ExprKind::InferredMember: {
            const auto& member = cast<ExprInferredMember>(e);
            return "." + member.name + (member.ctorArgs ? writtenList(*member.ctorArgs, "(", ")") : "");
        }
        case ExprKind::Member: return written(cast<ExprMember>(e).target) + "." + cast<ExprMember>(e).name;
        case ExprKind::Grouping: return "(" + written(cast<ExprGrouping>(e).expr) + ")";
        case ExprKind::Unary: return symbol(cast<ExprUnary>(e).op).value_or(ELLIPSIS) + written(cast<ExprUnary>(e).operand);
        case ExprKind::Binary: {
            const auto& binary = cast<ExprBinary>(e);
            std::optional<std::string> op = symbol(binary.op);
            return op ? written(binary.left) + " " + *op + " " + written(binary.right) : ELLIPSIS;
        }
        case ExprKind::Call: {
            const auto& call = cast<ExprCall>(e);
            return sourceSymbol(call.callee) + (call.typeArgs.empty() ? "" : joined(call.typeArgs, type, "<", ">")) + writtenList(call.args, "(", ")");
        }
        case ExprKind::NamedArg: return cast<ExprNamedArg>(e).name + ": " + written(cast<ExprNamedArg>(e).value);
        case ExprKind::ArrayLiteral: return writtenList(cast<ExprArrayLiteral>(e).elements, "[", "]");
        default: return ELLIPSIS;
    }
}

}  // namespace

Survey survey(std::vector<StdlibFile> sources) {
    std::stable_sort(sources.begin(), sources.end(), [](const StdlibFile& a, const StdlibFile& b) { return compareUtf16(a.path, b.path) < 0; });
    // Parsed in path order against one compile-time environment, as the
    // loader parses the library: a list one module binds (`Numbers`) is
    // iterated by another's `inline for`.
    Arena arena;
    TypeListEnv lists;
    EnumEnv enums;
    TypeListScopes listScopes;
    std::vector<Program> programs;
    for (const StdlibFile& source : sources) {
        Parser parser(arena, Lexer(source.source).tokenize(), &lists, &enums, false, &listScopes);
        programs.push_back(parser.parse());
    }
    // What a declaration's type or spec says decides its members' fate
    // wherever they are written, so it is read from every module first.
    OrderedSet<std::string> experimentalTypes;
    for (const Program& program : programs) {
        forEachDeclaration(program.items, [&](const TopLevel& item) {
            auto named = namedType(item);
            if (named && StabilityMarks::declares(*named->second, StabilityKind::EXPERIMENTAL)) experimentalTypes.add(named->first);
        });
    }
    Survey out;
    out.listing = HEADER;
    for (size_t i = 0; i < programs.size(); i++) {
        std::string name = programs[i].moduleName.value_or(sources[i].path);
        Module module(experimentalTypes);
        const std::vector<std::string>& lines = module.lines(programs[i]);
        for (const std::string& contradiction : module.contradictions) out.contradictions.push_back(name + ": " + contradiction);
        if (lines.empty()) continue;
        out.listing += "\n" + name + "  (" + sources[i].path + ")\n";
        for (const std::string& line : lines) out.listing += "  " + line + "\n";
    }
    return out;
}

std::string type(const TypeRef& ref) {
    switch (ref.kind()) {
        case TypeRefKind::None: return "";
        case TypeRefKind::Named: {
            const auto& named = cast<TypeRefNamed>(ref);
            std::vector<std::string> args;
            for (const TypeRef& arg : named.args) args.push_back(type(arg));
            for (const Expr& arg : named.valueArgs) args.push_back(expr(arg));
            return std::string(named.variadic ? "..." : "") + (named.qualifier ? *named.qualifier + "::" : "") + sourceSymbol(named.name) +
                   (args.empty() ? "" : "<" + join(args, ", ") + ">");
        }
        case TypeRefKind::Array: return "[" + type(cast<TypeRefArray>(ref).element) + "]";
        case TypeRefKind::Map: return "map[" + type(cast<TypeRefMap>(ref).key) + ", " + type(cast<TypeRefMap>(ref).value) + "]";
        case TypeRefKind::Set: return "set[" + type(cast<TypeRefSet>(ref).element) + "]";
        case TypeRefKind::Function: {
            const auto& function = cast<TypeRefFunction>(ref);
            std::string out;
            if (function.isEscaping) out += "escaping ";
            if (function.isInline) out += "inline ";
            std::string kind = surfaceName(function.kind);
            if (!kind.empty() && function.kind != CallableKind::FUNC) out += kind + " ";
            if (function.receivers.size() == 1) {
                out += type(function.receivers[0]) + ".";
            } else if (function.receivers.size() > 1) {
                out += joined(function.receivers, type, "(", ").");
            }
            return out + joined(function.params, type, "(", ")") + " -> " + type(function.ret);
        }
        case TypeRefKind::Tuple: return joined(cast<TypeRefTuple>(ref).elements, type, "(", ")");
        case TypeRefKind::Nullable: return type(cast<TypeRefNullable>(ref).inner) + "?";
        case TypeRefKind::Failable: {
            const auto& failable = cast<TypeRefFailable>(ref);
            return type(failable.ok) + " ?! " +
                   (failable.errSets.size() == 1 ? sourceSymbol(failable.errSets[0]) : joined(failable.errSets, sourceSymbol, "[", "]"));
        }
        case TypeRefKind::Pointer: return type(cast<TypeRefPointer>(ref).inner) + (cast<TypeRefPointer>(ref).mutable_ ? "^" : "*");
        case TypeRefKind::Const: return toString(ref);
        case TypeRefKind::Reference: {
            const auto& reference = cast<TypeRefReference>(ref);
            return type(reference.inner) + (reference.kind == RefKind::MUTABLE ? "!" : "&") +
                   (reference.origins.empty() ? "" : "|" + join(reference.origins, ", ") + "|");
        }
    }
    return "";
}

std::string expr(const Expr& expr) {
    std::string text = written(expr);
    return contains(text, ELLIPSIS) ? ELLIPSIS : text;
}

}  // namespace StdSurface

}  // namespace azora
