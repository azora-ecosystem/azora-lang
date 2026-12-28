// Stability marks, the uses of marked declarations, and their warnings (see stability.h).
#include "semantic/stability.h"

#include "base/failure.h"
#include "base/text.h"
#include "frontend/ast_util.h"
#include "frontend/suppressions.h"
#include "ir/mangling.h"

#include <algorithm>
#include <functional>
#include <deque>

namespace azora {

// -- StabilityMarks ----------------------------------------------------------------------

namespace StabilityMarks {

namespace {

/** The non-empty string a stability decorator gives for [name] (or its [positional] argument). */
std::optional<std::string> text(const Annotation& annotation, const std::string& name, std::optional<size_t> positional = std::nullopt) {
    Expr value;
    for (const auto& [argName, arg] : annotation.namedArgs) {
        if (argName == name) {
            value = arg;
            break;
        }
    }
    if (!value && positional && *positional < annotation.args.size()) value = annotation.args[*positional];
    const ExprStringLiteral* literal = as<ExprStringLiteral>(value);
    if (!literal || literal->value.empty()) return std::nullopt;
    return literal->value;
}

}  // namespace

std::vector<StabilityMark> of(const std::vector<Annotation>& annotations) {
    std::vector<StabilityMark> out;
    for (const Annotation& annotation : annotations) {
        if (annotation.name == DEPRECATED) {
            out.push_back(StabilityMark{StabilityKind::DEPRECATED, text(annotation, "since"), text(annotation, "replacement")});
        } else if (annotation.name == EXPERIMENTAL) {
            out.push_back(StabilityMark{StabilityKind::EXPERIMENTAL, text(annotation, "since", 0), std::nullopt});
        }
    }
    return out;
}

bool declares(const std::vector<Annotation>& annotations, StabilityKind kind) {
    for (const StabilityMark& mark : of(annotations)) {
        if (mark.kind == kind) return true;
    }
    return false;
}

bool suppresses(const std::vector<Annotation>& annotations, StabilityKind kind) {
    return Suppressions::suppresses(annotations, suppressionCase(kind));
}

const char* suppressionCase(StabilityKind kind) { return kind == StabilityKind::DEPRECATED ? DEPRECATED : EXPERIMENTAL; }

std::vector<StabilityMark> ofMember(const std::vector<Annotation>& member, const std::vector<Annotation>& block) {
    std::vector<StabilityMark> own = of(member);
    bool stableOrSince = std::any_of(member.begin(), member.end(), [](const Annotation& a) { return a.name == STABLE || a.name == SINCE; });
    std::vector<StabilityMark> result = own;
    for (const StabilityMark& mark : of(block)) {
        bool ownHasKind = std::any_of(own.begin(), own.end(), [&](const StabilityMark& m) { return m.kind == mark.kind; });
        if (!ownHasKind && !(mark.kind == StabilityKind::EXPERIMENTAL && stableOrSince)) result.push_back(mark);
    }
    return result;
}

}  // namespace StabilityMarks

// -- StabilityIndex ----------------------------------------------------------------------

std::vector<StabilityMark> StabilityIndex::get(const std::string& key) const {
    const std::vector<StabilityMark>* found = marks.get(key);
    return found ? *found : std::vector<StabilityMark>{};
}

StabilityIndex StabilityIndex::plus(const StabilityIndex& other) const {
    StabilityIndex result;
    result.marks = other.marks;
    for (const auto& [key, value] : marks) result.marks.set(key, value);
    return result;
}

StabilityIndex StabilityIndex::of(const Program& program) {
    StabilityIndex index;
    auto put = [&](const std::string& key, const std::vector<Annotation>& annotations) {
        std::vector<StabilityMark> found = StabilityMarks::of(annotations);
        if (!found.empty()) index.marks.set(key, found);
    };
    auto putMarks = [&](const std::string& key, const std::vector<StabilityMark>& found) {
        if (!found.empty()) index.marks.set(key, found);
    };
    std::function<void(const TopLevel&)> visit = [&](const TopLevel& item) {
        switch (item.kind()) {
        case TopLevelKind::Func: {
            const FuncDecl& decl = cast<TopLevelFunc>(item).decl;
            put("fn:" + decl.name, decl.annotations);
            break;
        }
        case TopLevelKind::FinDecl: put("value:" + cast<TopLevelFinDecl>(item).name, cast<TopLevelFinDecl>(item).annotations); break;
        case TopLevelKind::VarDecl: put("value:" + cast<TopLevelVarDecl>(item).name, cast<TopLevelVarDecl>(item).annotations); break;
        case TopLevelKind::LetDecl: put("value:" + cast<TopLevelLetDecl>(item).name, cast<TopLevelLetDecl>(item).annotations); break;
        case TopLevelKind::Pack: {
            const TopLevelPack& pack = cast<TopLevelPack>(item);
            put("type:" + pack.name, pack.annotations);
            for (const PackField& field : pack.fields) put("field:" + pack.name + "." + field.name, field.annotations);
            break;
        }
        case TopLevelKind::Solo: {
            const TopLevelSolo& solo = cast<TopLevelSolo>(item);
            put("type:" + solo.name, solo.annotations);
            for (const PackField& field : solo.fields) put("field:" + solo.name + "." + field.name, field.annotations);
            for (const FuncDecl& method : solo.methods) put("member:" + solo.name + "_" + method.name, method.annotations);
            break;
        }
        case TopLevelKind::Deco: put("type:" + cast<TopLevelDeco>(item).name, cast<TopLevelDeco>(item).annotations); break;
        case TopLevelKind::Enum: {
            const TopLevelEnum& e = cast<TopLevelEnum>(item);
            put("type:" + e.name, e.annotations);
            for (size_t i = 0; i < e.variants.size(); i++) {
                put("variant:" + e.name + "." + e.variants[i], i < e.variantAnnotations.size() ? e.variantAnnotations[i] : std::vector<Annotation>{});
            }
            break;
        }
        case TopLevelKind::Fail: {
            const TopLevelFail& f = cast<TopLevelFail>(item);
            put("type:" + f.name, f.annotations);
            for (size_t i = 0; i < f.variants.size(); i++) {
                put("variant:" + f.name + "." + f.variants[i], i < f.variantAnnotations.size() ? f.variantAnnotations[i] : std::vector<Annotation>{});
            }
            break;
        }
        case TopLevelKind::Slot: put("type:" + cast<TopLevelSlot>(item).name, cast<TopLevelSlot>(item).annotations); break;
        case TopLevelKind::TypeAlias: put("type:" + cast<TopLevelTypeAlias>(item).name, cast<TopLevelTypeAlias>(item).annotations); break;
        case TopLevelKind::Spec: {
            const TopLevelSpec& spec = cast<TopLevelSpec>(item);
            put("type:" + spec.name, spec.annotations);
            for (const FuncDecl& method : spec.methods) {
                putMarks("spec:" + spec.name + "." + method.name, StabilityMarks::ofMember(method.annotations, spec.annotations));
            }
            break;
        }
        case TopLevelKind::Impl: {
            const TopLevelImpl& impl = cast<TopLevelImpl>(item);
            for (const FuncDecl& method : impl.methods) {
                std::vector<StabilityMark> found = StabilityMarks::ofMember(method.annotations, impl.annotations);
                if (found.empty()) continue;
                if (method.name == "ctor") {
                    int arity = (int)method.params.size() - method.contextualParams;
                    putMarks("member:" + ctorFactorySymbol(impl.typeName, arity, method.isRepeated), found);
                } else {
                    putMarks("member:" + memberSymbol(impl.typeName, method.name), found);
                }
            }
            break;
        }
        case TopLevelKind::Bridge: {
            const TopLevelBridge& bridge = cast<TopLevelBridge>(item);
            for (const BridgeSig& sig : bridge.funcs) putMarks("fn:" + (sig.localName ? *sig.localName : sig.name), StabilityMarks::of(bridge.annotations));
            for (const BridgeValue& value : bridge.values) putMarks("value:" + value.name, StabilityMarks::of(bridge.annotations));
            break;
        }
        case TopLevelKind::InlineIf: {
            const TopLevelInlineIf& s = cast<TopLevelInlineIf>(item);
            for (const TopLevel& t : s.thenBranch) visit(t);
            if (s.elseBranch) {
                for (const TopLevel& t : *s.elseBranch) visit(t);
            }
            break;
        }
        case TopLevelKind::DeepInlineIf: {
            const TopLevelDeepInlineIf& s = cast<TopLevelDeepInlineIf>(item);
            for (const TopLevel& t : s.thenBranch) visit(t);
            if (s.elseBranch) {
                for (const TopLevel& t : *s.elseBranch) visit(t);
            }
            break;
        }
        case TopLevelKind::InlineBlock:
            for (const TopLevel& t : cast<TopLevelInlineBlock>(item).body) visit(t);
            break;
        case TopLevelKind::DeepInlineBlock:
            for (const TopLevel& t : cast<TopLevelDeepInlineBlock>(item).body) visit(t);
            break;
        default:
            break;
        }
    };
    for (const TopLevel& item : program.items) visit(item);
    for (TopLevelImpl* impl : program.tupleTemplates) visit(TopLevel(impl));
    return index;
}

// -- UserCode ----------------------------------------------------------------------------

bool UserCode::isStandardLibrary() const { return moduleName && (*moduleName == "std" || startsWith(*moduleName, "std.")); }

bool UserCode::isMember(const TopLevelImpl& impl, const FuncDecl& method) const {
    return isImpl(impl) && members.count(method.name + "|" + str(method.line) + "|" + str(method.column)) != 0;
}

bool UserCode::owns(const TopLevel& item) const {
    switch (item.kind()) {
    case TopLevelKind::Func: return isFunction(cast<TopLevelFunc>(item).decl.name);
    case TopLevelKind::FinDecl: return isValue(cast<TopLevelFinDecl>(item).name);
    case TopLevelKind::VarDecl: return isValue(cast<TopLevelVarDecl>(item).name);
    case TopLevelKind::LetDecl: return isValue(cast<TopLevelLetDecl>(item).name);
    case TopLevelKind::Pack: return isType(cast<TopLevelPack>(item).name);
    case TopLevelKind::Solo: return isType(cast<TopLevelSolo>(item).name);
    case TopLevelKind::Deco: return isType(cast<TopLevelDeco>(item).name);
    case TopLevelKind::Enum: return isType(cast<TopLevelEnum>(item).name);
    case TopLevelKind::Fail: return isType(cast<TopLevelFail>(item).name);
    case TopLevelKind::Slot: return isType(cast<TopLevelSlot>(item).name);
    case TopLevelKind::TypeAlias: return isType(cast<TopLevelTypeAlias>(item).name);
    case TopLevelKind::Spec: return isType(cast<TopLevelSpec>(item).name);
    case TopLevelKind::Impl: return isImpl(cast<TopLevelImpl>(item));
    case TopLevelKind::Bridge: {
        const TopLevelBridge& bridge = cast<TopLevelBridge>(item);
        for (const BridgeSig& sig : bridge.funcs) {
            if (isFunction(sig.localName ? *sig.localName : sig.name)) return true;
        }
        for (const BridgeValue& value : bridge.values) {
            if (isValue(value.name)) return true;
        }
        return false;
    }
    case TopLevelKind::Test:
    case TopLevelKind::Graph:
    case TopLevelKind::InlineIf:
    case TopLevelKind::DeepInlineIf:
    case TopLevelKind::InlineBlock:
    case TopLevelKind::DeepInlineBlock:
    case TopLevelKind::InlineFin:
    case TopLevelKind::InlineLet:
    case TopLevelKind::InlineVar:
    case TopLevelKind::InlineAssignment:
    case TopLevelKind::InlineAssert:
    case TopLevelKind::InlineTrace:
        return true;
    default:
        return false;
    }
}

UserCode UserCode::of(const Program& parsed) {
    UserCode user;
    std::function<void(const TopLevel&)> visit = [&](const TopLevel& item) {
        switch (item.kind()) {
        case TopLevelKind::Func: user.functions.insert(cast<TopLevelFunc>(item).decl.name); break;
        case TopLevelKind::FinDecl: user.values.insert(cast<TopLevelFinDecl>(item).name); break;
        case TopLevelKind::VarDecl: user.values.insert(cast<TopLevelVarDecl>(item).name); break;
        case TopLevelKind::LetDecl: user.values.insert(cast<TopLevelLetDecl>(item).name); break;
        case TopLevelKind::Pack: user.types.insert(cast<TopLevelPack>(item).name); break;
        case TopLevelKind::Solo: user.types.insert(cast<TopLevelSolo>(item).name); break;
        case TopLevelKind::Deco: user.types.insert(cast<TopLevelDeco>(item).name); break;
        case TopLevelKind::Enum: user.types.insert(cast<TopLevelEnum>(item).name); break;
        case TopLevelKind::Fail: user.types.insert(cast<TopLevelFail>(item).name); break;
        case TopLevelKind::Slot: user.types.insert(cast<TopLevelSlot>(item).name); break;
        case TopLevelKind::TypeAlias: user.types.insert(cast<TopLevelTypeAlias>(item).name); break;
        case TopLevelKind::Spec: user.types.insert(cast<TopLevelSpec>(item).name); break;
        case TopLevelKind::Impl:
            for (const FuncDecl& method : cast<TopLevelImpl>(item).methods) {
                user.members.insert(method.name + "|" + str(method.line) + "|" + str(method.column));
            }
            break;
        case TopLevelKind::Bridge: {
            const TopLevelBridge& bridge = cast<TopLevelBridge>(item);
            for (const BridgeSig& sig : bridge.funcs) user.functions.insert(sig.localName ? *sig.localName : sig.name);
            for (const BridgeValue& value : bridge.values) user.values.insert(value.name);
            break;
        }
        case TopLevelKind::InlineIf: {
            const TopLevelInlineIf& s = cast<TopLevelInlineIf>(item);
            for (const TopLevel& t : s.thenBranch) visit(t);
            if (s.elseBranch) {
                for (const TopLevel& t : *s.elseBranch) visit(t);
            }
            break;
        }
        case TopLevelKind::DeepInlineIf: {
            const TopLevelDeepInlineIf& s = cast<TopLevelDeepInlineIf>(item);
            for (const TopLevel& t : s.thenBranch) visit(t);
            if (s.elseBranch) {
                for (const TopLevel& t : *s.elseBranch) visit(t);
            }
            break;
        }
        case TopLevelKind::InlineBlock:
            for (const TopLevel& t : cast<TopLevelInlineBlock>(item).body) visit(t);
            break;
        case TopLevelKind::DeepInlineBlock:
            for (const TopLevel& t : cast<TopLevelDeepInlineBlock>(item).body) visit(t);
            break;
        default:
            break;
        }
    };
    for (const TopLevel& item : parsed.items) visit(item);
    user.moduleName = parsed.moduleName;
    user.moduleAnnotations = parsed.moduleAnnotations;
    return user;
}

// -- StabilityRecorder -------------------------------------------------------------------

namespace {

std::unordered_map<std::string, std::vector<Annotation>> typeAnnotationsOf(const Program& program) {
    std::unordered_map<std::string, std::vector<Annotation>> out;
    for (const TopLevel& item : program.items) {
        switch (item.kind()) {
        case TopLevelKind::Pack: out[cast<TopLevelPack>(item).name] = cast<TopLevelPack>(item).annotations; break;
        case TopLevelKind::Enum: out[cast<TopLevelEnum>(item).name] = cast<TopLevelEnum>(item).annotations; break;
        case TopLevelKind::Fail: out[cast<TopLevelFail>(item).name] = cast<TopLevelFail>(item).annotations; break;
        case TopLevelKind::Solo: out[cast<TopLevelSolo>(item).name] = cast<TopLevelSolo>(item).annotations; break;
        case TopLevelKind::Slot: out[cast<TopLevelSlot>(item).name] = cast<TopLevelSlot>(item).annotations; break;
        case TopLevelKind::Spec: out[cast<TopLevelSpec>(item).name] = cast<TopLevelSpec>(item).annotations; break;
        default: break;
        }
    }
    return out;
}

std::vector<Annotation> concat(std::vector<Annotation> a, const std::vector<Annotation>& b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

}  // namespace

void StabilityRecorder::attach(const Program& program) {
    uses.clear();
    owner = std::nullopt;
    if (!user) return;
    typeAnnotations = typeAnnotationsOf(program);
}

StabilityRecorder::Owner StabilityRecorder::enter(Owner next) {
    Owner previous = std::move(owner);
    owner = std::move(next);
    return previous;
}

StabilityRecorder::Owner StabilityRecorder::enterFunction(const FuncDecl& func) {
    return enter(user && user->isFunction(func.name) ? Owner(func.annotations) : std::nullopt);
}

StabilityRecorder::Owner StabilityRecorder::enterMethod(const TopLevelImpl& impl, const FuncDecl& method) {
    if (user && user->isMember(impl, method)) {
        auto found = typeAnnotations.find(impl.typeName);
        std::vector<Annotation> context = concat(concat(method.annotations, impl.annotations),
                                                 found == typeAnnotations.end() ? std::vector<Annotation>{} : found->second);
        return enter(Owner(std::move(context)));
    }
    return enter(std::nullopt);
}

StabilityRecorder::Owner StabilityRecorder::enterTest(const TopLevelTest& test) { return enter(user ? Owner(test.annotations) : std::nullopt); }

StabilityRecorder::Owner StabilityRecorder::enterValue(const std::string& name, const std::vector<Annotation>& annotations) {
    return enter(user && user->isValue(name) ? Owner(annotations) : std::nullopt);
}

StabilityRecorder::Owner StabilityRecorder::enterType(const std::string& name, const std::vector<Annotation>& annotations) {
    return enter(user && user->isType(name) ? Owner(annotations) : std::nullopt);
}

void StabilityRecorder::note(const std::string& key, const std::string& shown, int32_t line, int32_t column) {
    if (!owner) return;
    uses.push_back(StabilityUse{key, shown, line, column, *owner});
}

void StabilityRecorder::member(const std::string& symbol, const std::string& type, const std::string& name, int32_t line, int32_t column) {
    note("member:" + symbol, sourceSymbol(type) + "." + name, line, column);
}

void StabilityRecorder::field(const std::string& type, const std::string& name, int32_t line, int32_t column) {
    note("field:" + type + "." + name, sourceSymbol(type) + "." + name, line, column);
}

void StabilityRecorder::specMember(const std::string& spec, const std::string& name, int32_t line, int32_t column) {
    note("spec:" + spec + "." + name, sourceSymbol(spec) + "." + name, line, column);
}

void StabilityRecorder::inferred(const std::string& type, const std::string& name, int32_t line, int32_t column) {
    std::string shown = sourceSymbol(type) + "." + name;
    note("variant:" + type + "." + name, shown, line, column);
    note("fn:" + type + "__" + name, shown, line, column);
    note("value:" + type + "__" + name, shown, line, column);
}

void StabilityRecorder::constructor(const std::string& factory, const std::string& type, int32_t line, int32_t column) {
    note("member:" + factory, sourceSymbol(type) + ".ctor", line, column);
}

// -- WrittenUses -------------------------------------------------------------------------

namespace {

struct Walker {
    Walker(const StabilityIndex& index, std::unordered_map<std::string, std::vector<Annotation>> typeAnnotations)
        : index(index), typeAnnotations(std::move(typeAnnotations)) {}

    const StabilityIndex& index;
    std::unordered_map<std::string, std::vector<Annotation>> typeAnnotations;
    std::vector<StabilityUse> uses;
    /** Lexical scopes of local bindings, innermost last. */
    std::deque<std::unordered_set<std::string>> locals;
    /** Type parameters in scope, which a type name may mean instead of a declaration. */
    std::deque<std::unordered_set<std::string>> typeParams;
    std::vector<Annotation> context;
    int32_t line = 0;

    bool isLocal(const std::string& name) const {
        for (const auto& scope : locals) {
            if (scope.count(name)) return true;
        }
        return false;
    }
    bool isTypeParam(const std::string& name) const {
        for (const auto& scope : typeParams) {
            if (scope.count(name)) return true;
        }
        return false;
    }
    void define(const std::string& name) {
        if (locals.empty()) locals.emplace_back();
        locals.back().insert(name);
    }
    template <class F>
    void scoped(F block) {
        locals.emplace_back();
        try {
            block();
        } catch (...) {
            locals.pop_back();
            throw;
        }
        locals.pop_back();
    }
    template <class F>
    void withTypeParams(const std::vector<std::string>& names, F block) {
        typeParams.emplace_back(names.begin(), names.end());
        try {
            block();
        } catch (...) {
            typeParams.pop_back();
            throw;
        }
        typeParams.pop_back();
    }
    template <class F>
    void inside(const std::vector<Annotation>& annotations, F block) {
        std::vector<Annotation> saved = context;
        context = concat(annotations, context);
        try {
            block();
        } catch (...) {
            context = saved;
            throw;
        }
        context = saved;
    }

    void use(const std::string& key, const std::string& shown, int32_t atLine, int32_t column) {
        if (!index.isMarked(key)) return;
        uses.push_back(StabilityUse{key, shown, atLine > 0 ? atLine : line, column, context});
    }

    // Declarations.

    void visitItem(const TopLevel& item, const UserCode& user) {
        switch (item.kind()) {
        case TopLevelKind::Impl: {
            const TopLevelImpl& impl = cast<TopLevelImpl>(item);
            if (user.isImpl(impl)) this->impl(impl, user);
            break;
        }
        case TopLevelKind::InlineIf: {
            const TopLevelInlineIf& s = cast<TopLevelInlineIf>(item);
            expr(s.condition);
            for (const TopLevel& t : s.thenBranch) visitItem(t, user);
            if (s.elseBranch) {
                for (const TopLevel& t : *s.elseBranch) visitItem(t, user);
            }
            break;
        }
        case TopLevelKind::DeepInlineIf: {
            const TopLevelDeepInlineIf& s = cast<TopLevelDeepInlineIf>(item);
            expr(s.condition);
            for (const TopLevel& t : s.thenBranch) visitItem(t, user);
            if (s.elseBranch) {
                for (const TopLevel& t : *s.elseBranch) visitItem(t, user);
            }
            break;
        }
        case TopLevelKind::InlineBlock:
            for (const TopLevel& t : cast<TopLevelInlineBlock>(item).body) visitItem(t, user);
            break;
        case TopLevelKind::DeepInlineBlock:
            for (const TopLevel& t : cast<TopLevelDeepInlineBlock>(item).body) visitItem(t, user);
            break;
        default:
            if (user.owns(item)) declaration(item);
            break;
        }
    }

    void impl(const TopLevelImpl& item, const UserCode& user) {
        line = item.line;
        auto found = typeAnnotations.find(item.typeName);
        std::vector<Annotation> typeContext = concat(item.annotations, found == typeAnnotations.end() ? std::vector<Annotation>{} : found->second);
        withTypeParams(item.typeParams, [&] {
            inside(typeContext, [&] {
                annotations(item.annotations);
                typeName(item.typeName, item.line, item.column);
                if (item.traitName) typeName(*item.traitName, item.traitLine, item.traitColumn);
                for (const TypeRef& arg : item.traitArgs) type(arg);
                for (const Expr& arg : item.decoratorArgs) expr(arg);
                for (const auto& [_, arg] : item.decoratorNamedArgs) expr(arg);
                for (const FuncDecl& method : item.methods) {
                    if (user.isMember(item, method)) function(method);
                }
            });
        });
    }

    void declaration(const TopLevel& item) {
        switch (item.kind()) {
        case TopLevelKind::Func: function(cast<TopLevelFunc>(item).decl); break;
        case TopLevelKind::FinDecl: {
            const TopLevelFinDecl& d = cast<TopLevelFinDecl>(item);
            global(d.annotations, d.type, d.initializer, d.line);
            break;
        }
        case TopLevelKind::VarDecl: {
            const TopLevelVarDecl& d = cast<TopLevelVarDecl>(item);
            global(d.annotations, d.type, d.initializer, d.line);
            break;
        }
        case TopLevelKind::LetDecl: {
            const TopLevelLetDecl& d = cast<TopLevelLetDecl>(item);
            global(d.annotations, d.type, d.initializer, d.line);
            break;
        }
        case TopLevelKind::InlineFin: {
            const TopLevelInlineFin& d = cast<TopLevelInlineFin>(item);
            line = d.line;
            expr(d.initializer);
            break;
        }
        case TopLevelKind::InlineLet: {
            const TopLevelInlineLet& d = cast<TopLevelInlineLet>(item);
            line = d.line;
            expr(d.initializer);
            break;
        }
        case TopLevelKind::InlineVar: {
            const TopLevelInlineVar& d = cast<TopLevelInlineVar>(item);
            line = d.line;
            expr(d.initializer);
            break;
        }
        case TopLevelKind::InlineAssignment: {
            const TopLevelInlineAssignment& d = cast<TopLevelInlineAssignment>(item);
            line = d.line;
            expr(d.value);
            break;
        }
        case TopLevelKind::InlineAssert: {
            const TopLevelInlineAssert& d = cast<TopLevelInlineAssert>(item);
            line = d.line;
            expr(d.condition);
            expr(d.message);
            break;
        }
        case TopLevelKind::InlineTrace: {
            const TopLevelInlineTrace& d = cast<TopLevelInlineTrace>(item);
            line = d.line;
            expr(d.message);
            if (d.level) expr(d.level);
            break;
        }
        case TopLevelKind::Test: {
            const TopLevelTest& test = cast<TopLevelTest>(item);
            line = test.line;
            inside(test.annotations, [&] {
                annotations(test.annotations);
                scoped([&] { stmts(test.body); });
            });
            break;
        }
        case TopLevelKind::Pack: {
            const TopLevelPack& pack = cast<TopLevelPack>(item);
            line = pack.line;
            inside(pack.annotations, [&] {
                annotations(pack.annotations);
                std::vector<std::string> params = pack.typeParams;
                for (const std::string& c : pack.constParams) params.push_back(c);
                withTypeParams(params, [&] {
                    if (pack.whereClause) expr(pack.whereClause);
                    for (const PackField& field : pack.fields) {
                        inside(field.annotations, [&] {
                            annotations(field.annotations);
                            type(field.type);
                            if (field.default_) expr(field.default_);
                            if (field.condition) expr(field.condition);
                        });
                    }
                });
            });
            break;
        }
        case TopLevelKind::Solo: {
            const TopLevelSolo& solo = cast<TopLevelSolo>(item);
            line = solo.line;
            inside(solo.annotations, [&] {
                annotations(solo.annotations);
                for (const PackField& field : solo.fields) {
                    annotations(field.annotations);
                    type(field.type);
                    if (field.default_) expr(field.default_);
                }
                for (const FuncDecl& method : solo.methods) function(method);
            });
            break;
        }
        case TopLevelKind::Deco: {
            const TopLevelDeco& deco = cast<TopLevelDeco>(item);
            line = deco.line;
            inside(deco.annotations, [&] {
                annotations(deco.annotations);
                for (const PackField& field : deco.fields) {
                    type(field.type);
                    if (field.default_) expr(field.default_);
                }
            });
            break;
        }
        case TopLevelKind::Enum: {
            const TopLevelEnum& e = cast<TopLevelEnum>(item);
            line = e.line;
            inside(e.annotations, [&] {
                annotations(e.annotations);
                for (const auto& list : e.variantAnnotations) annotations(list);
            });
            break;
        }
        case TopLevelKind::Fail: {
            const TopLevelFail& f = cast<TopLevelFail>(item);
            line = f.line;
            inside(f.annotations, [&] {
                annotations(f.annotations);
                for (const auto& list : f.variantAnnotations) annotations(list);
                withTypeParams(f.typeParams, [&] {
                    for (const auto& payload : f.variantPayloads) {
                        for (const TypeRef& t : payload) type(t);
                    }
                });
            });
            break;
        }
        case TopLevelKind::Slot: {
            const TopLevelSlot& s = cast<TopLevelSlot>(item);
            line = s.line;
            inside(s.annotations, [&] {
                annotations(s.annotations);
                withTypeParams(s.typeParams, [&] {
                    for (const SlotVariant& v : s.variants) {
                        for (const TypeRef& t : v.payloadTypes) type(t);
                    }
                });
            });
            break;
        }
        case TopLevelKind::TypeAlias: {
            const TopLevelTypeAlias& a = cast<TopLevelTypeAlias>(item);
            line = a.line;
            inside(a.annotations, [&] {
                annotations(a.annotations);
                withTypeParams(a.typeParams, [&] { type(a.type); });
            });
            break;
        }
        case TopLevelKind::Spec: {
            const TopLevelSpec& spec = cast<TopLevelSpec>(item);
            line = spec.line;
            inside(spec.annotations, [&] {
                annotations(spec.annotations);
                withTypeParams(spec.typeParams, [&] {
                    for (const TypeRef& p : spec.parents) type(p);
                    for (const TypeRef& r : spec.requires_) type(r);
                    for (const FuncDecl& method : spec.methods) function(method);
                });
            });
            break;
        }
        case TopLevelKind::Bridge: {
            const TopLevelBridge& bridge = cast<TopLevelBridge>(item);
            line = bridge.line;
            inside(bridge.annotations, [&] {
                annotations(bridge.annotations);
                for (const BridgeSig& sig : bridge.funcs) {
                    line = sig.line;
                    withTypeParams(sig.typeParams, [&] {
                        for (const Param& p : sig.params) param(p, false);
                        type(sig.returnType);
                    });
                }
                for (const BridgeValue& value : bridge.values) {
                    line = value.line;
                    type(value.type);
                    expr(value.initializer);
                }
            });
            break;
        }
        case TopLevelKind::Graph: {
            const TopLevelGraph& graph = cast<TopLevelGraph>(item);
            line = graph.line;
            for (const GraphReg& registration : graph.registrations) {
                typeName(registration.typeName, registration.line, registration.column);
                for (const Expr& arg : registration.args) expr(arg);
                for (const std::string& spec : registration.bindSpecs) typeName(spec, registration.line, registration.column);
            }
            break;
        }
        default:
            break;
        }
    }

    void global(const std::vector<Annotation>& annotationList, const TypeRef& ref, const Expr& initializer, int32_t at) {
        line = at;
        inside(annotationList, [&] {
            annotations(annotationList);
            if (ref) type(ref);
            expr(initializer);
        });
    }

    void function(const FuncDecl& decl) {
        int32_t savedLine = line;
        line = decl.line;
        inside(decl.annotations, [&] {
            annotations(decl.annotations);
            std::vector<std::string> params = decl.typeParams;
            for (const std::string& c : decl.constParams) params.push_back(c);
            withTypeParams(params, [&] {
                scoped([&] {
                    if (decl.declaresReceiver) define(decl.receiverName);
                    define("self");
                    for (const std::string& c : decl.constParams) define(c);
                    for (const Param& p : decl.params) param(p, true);
                    if (decl.returnType.isExplicit()) type(decl.returnType.ref);
                    if (decl.whereClause) expr(decl.whereClause);
                    stmts(decl.body);
                });
            });
        });
        line = savedLine;
    }

    void param(const Param& p, bool defines) {
        annotations(p.annotations);
        type(p.type);
        if (p.defaultValue) expr(p.defaultValue);
        if (defines) define(p.name);
    }

    void annotations(const std::vector<Annotation>& list) {
        for (const Annotation& annotation : list) {
            typeName(annotation.name, annotation.line, annotation.column);
            for (const Expr& arg : annotation.args) expr(arg);
            for (const auto& [_, arg] : annotation.namedArgs) expr(arg);
        }
    }

    // Types.

    void typeName(const std::string& name, int32_t at, int32_t column) {
        if (isTypeParam(name)) return;
        use("type:" + name, sourceSymbol(name), at, column);
    }

    void type(const TypeRef& ref) {
        switch (ref.kind()) {
        case TypeRefKind::Named: {
            const TypeRefNamed& named = cast<TypeRefNamed>(ref);
            typeName(named.name, named.line, named.column);
            for (const TypeRef& arg : named.args) type(arg);
            for (const Expr& arg : named.valueArgs) expr(arg);
            break;
        }
        case TypeRefKind::Array: type(cast<TypeRefArray>(ref).element); break;
        case TypeRefKind::Map:
            type(cast<TypeRefMap>(ref).key);
            type(cast<TypeRefMap>(ref).value);
            break;
        case TypeRefKind::Set: type(cast<TypeRefSet>(ref).element); break;
        case TypeRefKind::Function: {
            const TypeRefFunction& f = cast<TypeRefFunction>(ref);
            for (const TypeRef& r : f.receivers) type(r);
            for (const TypeRef& p : f.params) type(p);
            type(f.ret);
            break;
        }
        case TypeRefKind::Tuple:
            for (const TypeRef& e : cast<TypeRefTuple>(ref).elements) type(e);
            break;
        case TypeRefKind::Nullable: type(cast<TypeRefNullable>(ref).inner); break;
        case TypeRefKind::Failable: {
            const TypeRefFailable& f = cast<TypeRefFailable>(ref);
            type(f.ok);
            for (const std::string& set : f.errSets) typeName(set, 0, 0);
            break;
        }
        case TypeRefKind::Pointer: type(cast<TypeRefPointer>(ref).inner); break;
        case TypeRefKind::Reference: type(cast<TypeRefReference>(ref).inner); break;
        case TypeRefKind::Const:
        case TypeRefKind::None: break;
        }
    }

    void annotation(const TypeAnnotation& t) {
        if (t.isExplicit()) type(t.ref);
    }

    // Statements.

    void stmts(const std::vector<Stmt>& list) {
        for (const Stmt& s : list) stmt(s);
    }

    void block(const std::vector<Stmt>& list) {
        scoped([&] { stmts(list); });
    }

    void stmt(const Stmt& s) {
        int32_t at = lineOf(s);
        if (at > 0) line = at;
        switch (s.kind()) {
        case StmtKind::Import: break;
        case StmtKind::Exchange:
            expr(cast<StmtExchange>(s).left);
            expr(cast<StmtExchange>(s).right);
            break;
        case StmtKind::VarDecl: {
            const StmtVarDecl& d = cast<StmtVarDecl>(s);
            annotation(d.type);
            expr(d.initializer);
            define(d.name);
            break;
        }
        case StmtKind::FinDecl: {
            const StmtFinDecl& d = cast<StmtFinDecl>(s);
            annotation(d.type);
            expr(d.initializer);
            define(d.name);
            break;
        }
        case StmtKind::LetDecl: {
            const StmtLetDecl& d = cast<StmtLetDecl>(s);
            annotation(d.type);
            expr(d.initializer);
            define(d.name);
            break;
        }
        case StmtKind::RemDecl: {
            const StmtRemDecl& d = cast<StmtRemDecl>(s);
            annotation(d.type);
            expr(d.initializer);
            define(d.name);
            break;
        }
        case StmtKind::InlineFin: {
            const StmtInlineFin& d = cast<StmtInlineFin>(s);
            annotation(d.type);
            expr(d.initializer);
            define(d.name);
            break;
        }
        case StmtKind::InlineLet: {
            const StmtInlineLet& d = cast<StmtInlineLet>(s);
            annotation(d.type);
            expr(d.initializer);
            define(d.name);
            break;
        }
        case StmtKind::InlineVar: {
            const StmtInlineVar& d = cast<StmtInlineVar>(s);
            annotation(d.type);
            expr(d.initializer);
            define(d.name);
            break;
        }
        case StmtKind::InlineAssignment:
            assigned(cast<StmtInlineAssignment>(s).name);
            expr(cast<StmtInlineAssignment>(s).value);
            break;
        case StmtKind::Assignment:
            assigned(cast<StmtAssignment>(s).name);
            expr(cast<StmtAssignment>(s).value);
            break;
        case StmtKind::DeepInlineBlock: block(cast<StmtDeepInlineBlock>(s).body); break;
        case StmtKind::InlineBlock: block(cast<StmtInlineBlock>(s).body); break;
        case StmtKind::NoInline: stmt(cast<StmtNoInline>(s).stmt); break;
        case StmtKind::Return:
            if (cast<StmtReturn>(s).value) expr(cast<StmtReturn>(s).value);
            break;
        case StmtKind::ExprStmt: expr(cast<StmtExprStmt>(s).expr); break;
        case StmtKind::Scope: block(cast<StmtScope>(s).body); break;
        case StmtKind::If: {
            const StmtIf& i = cast<StmtIf>(s);
            expr(i.condition);
            block(i.thenBranch);
            if (i.elseBranch) block(*i.elseBranch);
            break;
        }
        case StmtKind::InlineIf: {
            const StmtInlineIf& i = cast<StmtInlineIf>(s);
            expr(i.condition);
            block(i.thenBranch);
            if (i.elseBranch) block(*i.elseBranch);
            break;
        }
        case StmtKind::DeepInlineIf: {
            const StmtDeepInlineIf& i = cast<StmtDeepInlineIf>(s);
            expr(i.condition);
            block(i.thenBranch);
            if (i.elseBranch) block(*i.elseBranch);
            break;
        }
        case StmtKind::Assert:
            expr(cast<StmtAssert>(s).condition);
            expr(cast<StmtAssert>(s).message);
            break;
        case StmtKind::InlineAssert:
            expr(cast<StmtInlineAssert>(s).condition);
            expr(cast<StmtInlineAssert>(s).message);
            break;
        case StmtKind::Trace:
            expr(cast<StmtTrace>(s).message);
            if (cast<StmtTrace>(s).level) expr(cast<StmtTrace>(s).level);
            break;
        case StmtKind::InlineTrace:
            expr(cast<StmtInlineTrace>(s).message);
            if (cast<StmtInlineTrace>(s).level) expr(cast<StmtInlineTrace>(s).level);
            break;
        case StmtKind::While:
            expr(cast<StmtWhile>(s).condition);
            block(cast<StmtWhile>(s).body);
            break;
        case StmtKind::For: {
            const StmtFor& f = cast<StmtFor>(s);
            expr(f.iterable);
            if (f.step) expr(f.step);
            if (f.declaredType) type(f.declaredType);
            scoped([&] {
                define(f.name);
                if (f.indexName) define(*f.indexName);
                stmts(f.body);
            });
            break;
        }
        case StmtKind::InlineFor: {
            const StmtInlineFor& f = cast<StmtInlineFor>(s);
            expr(f.iterable);
            scoped([&] {
                define(f.name);
                if (f.indexName) define(*f.indexName);
                stmts(f.body);
            });
            break;
        }
        case StmtKind::Loop: {
            const StmtLoop& l = cast<StmtLoop>(s);
            if (l.iterable) expr(l.iterable);
            if (l.everySeconds) expr(l.everySeconds);
            block(l.body);
            break;
        }
        case StmtKind::Break:
            if (cast<StmtBreak>(s).value) expr(cast<StmtBreak>(s).value);
            break;
        case StmtKind::Continue: break;
        case StmtKind::IndexAssign:
            expr(cast<StmtIndexAssign>(s).target);
            expr(cast<StmtIndexAssign>(s).index);
            expr(cast<StmtIndexAssign>(s).value);
            break;
        case StmtKind::MemberAssign: {
            const StmtMemberAssign& m = cast<StmtMemberAssign>(s);
            expr(m.target);
            if (m.nameExpr) expr(m.nameExpr);
            qualified(m.target, m.name, m.line, m.column);
            expr(m.value);
            break;
        }
        case StmtKind::When: {
            const StmtWhen& w = cast<StmtWhen>(s);
            expr(w.scrutinee);
            for (const WhenBranch& branch : w.branches) {
                scoped([&] {
                    for (const Expr& p : branch.patterns) pattern(p);
                    stmts(branch.body);
                });
            }
            if (w.elseBranch) block(*w.elseBranch);
            break;
        }
        case StmtKind::Throw: expr(cast<StmtThrow>(s).value); break;
        case StmtKind::Panic: expr(cast<StmtPanic>(s).message); break;
        case StmtKind::DerefAssign:
            expr(cast<StmtDerefAssign>(s).target);
            expr(cast<StmtDerefAssign>(s).value);
            break;
        case StmtKind::Yield: expr(cast<StmtYield>(s).value); break;
        case StmtKind::Try: {
            const StmtTry& t = cast<StmtTry>(s);
            block(t.body);
            if (t.catchBody) {
                scoped([&] {
                    if (t.catchName) define(*t.catchName);
                    stmts(*t.catchBody);
                });
            }
            break;
        }
        case StmtKind::Defer: block(cast<StmtDefer>(s).body); break;
        case StmtKind::Effect: {
            const StmtEffect& e = cast<StmtEffect>(s);
            if (e.dependencies) {
                for (const Expr& d : *e.dependencies) expr(d);
            }
            if (e.condition) expr(e.condition);
            block(e.body);
            break;
        }
        case StmtKind::UsingContext: {
            const StmtUsingContext& u = cast<StmtUsingContext>(s);
            for (const Expr& v : u.values) expr(v);
            block(u.body);
            break;
        }
        case StmtKind::None: break;
        }
    }

    /** A write to a name: a global written from here is used. */
    void assigned(const std::string& name) {
        if (isLocal(name)) return;
        use("value:" + name, sourceSymbol(name), line, 0);
    }

    /** A `when` pattern: a bare name inside a case's payload binds what the case carries. */
    void pattern(const Expr& p) {
        auto payload = [&](const std::vector<Expr>& args) {
            for (const Expr& arg : args) {
                if (const ExprIdentifier* id = as<ExprIdentifier>(arg)) {
                    define(id->name);
                } else {
                    expr(arg);
                }
            }
        };
        switch (p.kind()) {
        case ExprKind::InferredMember: {
            const ExprInferredMember& m = cast<ExprInferredMember>(p);
            if (m.ctorArgs) payload(*m.ctorArgs);
            break;
        }
        case ExprKind::MethodCall: {
            const ExprMethodCall& m = cast<ExprMethodCall>(p);
            expr(m.target);
            qualified(m.target, m.name, m.line, m.column);
            for (const TypeRef& t : m.typeArgs) type(t);
            payload(m.args);
            break;
        }
        case ExprKind::Call: {
            const ExprCall& c = cast<ExprCall>(p);
            callee(c.callee, c.line, c.column);
            for (const TypeRef& t : c.typeArgs) type(t);
            payload(c.args);
            break;
        }
        default:
            expr(p);
            break;
        }
    }

    // Expressions.

    void callee(const std::string& name, int32_t at, int32_t column) {
        if (isLocal(name)) return;
        use("fn:" + name, sourceSymbol(name), at, column);
        typeName(name, at, column);
        use("value:" + name, sourceSymbol(name), at, column);
    }

    /** `Type.name` written with a type in front: a case, or a member lifted to its type. */
    void qualified(const Expr& target, const std::string& name, int32_t at, int32_t column) {
        const ExprIdentifier* id = as<ExprIdentifier>(target);
        if (!id) return;
        const std::string& owner = id->name;
        if (isLocal(owner)) return;
        use("variant:" + owner + "." + name, sourceSymbol(owner) + "." + name, at, column);
        use("fn:" + owner + "__" + name, sourceSymbol(owner) + "." + name, at, column);
        use("value:" + owner + "__" + name, sourceSymbol(owner) + "." + name, at, column);
    }

    void lambda(const ExprLambda& e) {
        withTypeParams(e.typeParams, [&] {
            scoped([&] {
                for (const Param& r : e.receivers) param(r, true);
                for (const Param& p : e.params) param(p, true);
                if (!e.paramsWritten || e.params.empty()) define("it");
                stmts(e.body);
            });
        });
    }

    void expr(const Expr& e) {
        switch (e.kind()) {
        case ExprKind::IntLiteral:
        case ExprKind::DoubleLiteral:
        case ExprKind::CharLiteral:
        case ExprKind::StringLiteral:
        case ExprKind::BoolLiteral:
        case ExprKind::NullLiteral:
        case ExprKind::None: break;
        case ExprKind::Identifier: {
            const ExprIdentifier& id = cast<ExprIdentifier>(e);
            if (isLocal(id.name)) return;
            use("value:" + id.name, sourceSymbol(id.name), id.line, id.column);
            use("fn:" + id.name, sourceSymbol(id.name), id.line, id.column);
            typeName(id.name, id.line, id.column);
            break;
        }
        case ExprKind::UpperScopeAccess: {
            const ExprUpperScopeAccess& u = cast<ExprUpperScopeAccess>(e);
            use("value:" + u.name, sourceSymbol(u.name), u.line, u.column);
            break;
        }
        case ExprKind::Binary:
            expr(cast<ExprBinary>(e).left);
            expr(cast<ExprBinary>(e).right);
            break;
        case ExprKind::Unary: expr(cast<ExprUnary>(e).operand); break;
        case ExprKind::IncDec: expr(cast<ExprIncDec>(e).target); break;
        case ExprKind::Call: {
            const ExprCall& c = cast<ExprCall>(e);
            callee(c.callee, c.line, c.column);
            for (const TypeRef& t : c.typeArgs) type(t);
            if (c.receiver) expr(c.receiver);
            for (const Expr& a : c.args) expr(a);
            break;
        }
        case ExprKind::Grouping: expr(cast<ExprGrouping>(e).expr); break;
        case ExprKind::MapEntryArg:
            expr(cast<ExprMapEntryArg>(e).key);
            expr(cast<ExprMapEntryArg>(e).value);
            break;
        case ExprKind::Range:
            expr(cast<ExprRange>(e).from);
            expr(cast<ExprRange>(e).to);
            break;
        case ExprKind::ArrayLiteral:
            for (const Expr& x : cast<ExprArrayLiteral>(e).elements) expr(x);
            break;
        case ExprKind::SetLiteral:
            for (const Expr& x : cast<ExprSetLiteral>(e).elements) expr(x);
            break;
        case ExprKind::Index:
            expr(cast<ExprIndex>(e).target);
            expr(cast<ExprIndex>(e).index);
            break;
        // The type a `.Case` belongs to is the position's; the resolver names it.
        case ExprKind::InferredMember: {
            const ExprInferredMember& m = cast<ExprInferredMember>(e);
            if (m.ctorArgs) {
                for (const Expr& a : *m.ctorArgs) expr(a);
            }
            if (m.scopeRead) expr(Expr(m.scopeRead));
            break;
        }
        case ExprKind::Member: {
            const ExprMember& m = cast<ExprMember>(e);
            expr(m.target);
            if (m.nameExpr) expr(m.nameExpr);
            qualified(m.target, m.name, m.line, m.column);
            break;
        }
        case ExprKind::MethodCall: {
            const ExprMethodCall& m = cast<ExprMethodCall>(e);
            expr(m.target);
            qualified(m.target, m.name, m.line, m.column);
            for (const TypeRef& t : m.typeArgs) type(t);
            for (const Expr& a : m.args) expr(a);
            break;
        }
        case ExprKind::StringTemplate:
            for (const StringTemplatePart& part : cast<ExprStringTemplate>(e).parts) {
                if (!part.isLiteral) expr(part.expr);
            }
            break;
        case ExprKind::TupleLit:
            for (const Expr& x : cast<ExprTupleLit>(e).elements) expr(x);
            break;
        case ExprKind::VariantLit:
            for (const Expr& x : cast<ExprVariantLit>(e).elements) expr(x);
            break;
        case ExprKind::TupleAccess: expr(cast<ExprTupleAccess>(e).target); break;
        case ExprKind::CatchExpr:
            expr(cast<ExprCatchExpr>(e).expr);
            expr(cast<ExprCatchExpr>(e).fallback);
            break;
        case ExprKind::TryPropagate: expr(cast<ExprTryPropagate>(e).expr); break;
        case ExprKind::IfExpr:
            expr(cast<ExprIfExpr>(e).condition);
            expr(cast<ExprIfExpr>(e).thenExpr);
            expr(cast<ExprIfExpr>(e).elseExpr);
            break;
        case ExprKind::Seal: expr(cast<ExprSeal>(e).value); break;
        case ExprKind::Lambda: lambda(cast<ExprLambda>(e)); break;
        case ExprKind::InlineForArgs: {
            const ExprInlineForArgs& f = cast<ExprInlineForArgs>(e);
            expr(f.iterable);
            scoped([&] {
                define(f.name);
                if (f.indexName) define(*f.indexName);
                expr(f.body);
            });
            break;
        }
        case ExprKind::NamedArg: expr(cast<ExprNamedArg>(e).value); break;
        case ExprKind::NullCoalesce:
            expr(cast<ExprNullCoalesce>(e).left);
            expr(cast<ExprNullCoalesce>(e).right);
            break;
        case ExprKind::SafeMember: expr(cast<ExprSafeMember>(e).target); break;
        case ExprKind::Cast:
            expr(cast<ExprCast>(e).expr);
            type(cast<ExprCast>(e).targetType);
            break;
        case ExprKind::IsCheck: {
            const ExprIsCheck& i = cast<ExprIsCheck>(e);
            expr(i.expr);
            typeName(i.typeName, i.line, i.column);
            for (const TypeRef& t : i.typeArgs) type(t);
            break;
        }
        case ExprKind::InCheck:
            expr(cast<ExprInCheck>(e).value);
            expr(cast<ExprInCheck>(e).collection);
            break;
        case ExprKind::MapLit:
            for (const auto& [k, v] : cast<ExprMapLit>(e).entries) {
                expr(k);
                expr(v);
            }
            break;
        case ExprKind::Alloc: expr(cast<ExprAlloc>(e).value); break;
        case ExprKind::Deref: expr(cast<ExprDeref>(e).target); break;
        case ExprKind::Isolated: expr(cast<ExprIsolated>(e).value); break;
        case ExprKind::Await: expr(cast<ExprAwait>(e).value); break;
        case ExprKind::Inject: {
            const ExprInject& i = cast<ExprInject>(e);
            typeName(i.typeName, i.line, i.column);
            break;
        }
        case ExprKind::Spread: expr(cast<ExprSpread>(e).array); break;
        // Expanded before analysis; what it expands to was written by its macro.
        case ExprKind::MetaInvoke:
            for (const Expr& a : cast<ExprMetaInvoke>(e).args) expr(a);
            break;
        case ExprKind::Slice: {
            const ExprSlice& s = cast<ExprSlice>(e);
            expr(s.target);
            if (s.start) expr(s.start);
            if (s.stop) expr(s.stop);
            if (s.step) expr(s.step);
            break;
        }
        }
    }
};

}  // namespace

namespace WrittenUses {

std::vector<StabilityUse> collect(const Program& program, const UserCode& user, const StabilityIndex& index) {
    Walker walker(index, typeAnnotationsOf(program));
    for (const TopLevel& item : program.items) walker.visitItem(item, user);
    return walker.uses;
}

}  // namespace WrittenUses

// -- StabilityReport ---------------------------------------------------------------------

namespace StabilityReport {

std::vector<std::string> warnings(const std::vector<StabilityUse>& uses, const StabilityIndex& index, const UserCode& user, bool reportExperimental) {
    OrderedSet<std::string> out;
    std::unordered_set<std::string> seen;
    std::vector<const StabilityUse*> ordered;
    for (const StabilityUse& use : uses) ordered.push_back(&use);
    std::stable_sort(ordered.begin(), ordered.end(), [](const StabilityUse* a, const StabilityUse* b) {
        if (a->line != b->line) return a->line < b->line;
        return a->column < b->column;
    });
    for (const StabilityUse* use : ordered) {
        if (!seen.insert(use->key + "|" + str(use->line) + "|" + str(use->column)).second) continue;
        for (const StabilityMark& mark : index.get(use->key)) {
            if (StabilityMarks::declares(use->context, mark.kind)) continue;
            if (StabilityMarks::suppresses(use->context, mark.kind)) continue;
            if (StabilityMarks::suppresses(user.moduleAnnotations, mark.kind)) continue;
            if (mark.kind == StabilityKind::DEPRECATED) {
                std::string text = "warning: line " + str(use->line) + ": '" + use->shown + "' is deprecated";
                if (mark.since) text += " since " + *mark.since;
                if (mark.replacement) text += " - use '" + *mark.replacement + "' instead";
                out.add(text);
            } else if (reportExperimental && !user.isStandardLibrary()) {
                std::string text = "warning: line " + str(use->line) + ": '" + use->shown + "' is experimental";
                if (mark.since) text += " (since " + *mark.since + ")";
                text += " and may change or be removed in any release";
                out.add(text);
            }
        }
    }
    return out.items;
}

}  // namespace StabilityReport

}  // namespace azora
