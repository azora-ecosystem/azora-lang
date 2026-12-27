// The bound checker.
//
// A bound is one requirement however it is spelled - `pack Box<T: Shape>` or
// `pack Box<T> where T: Shape` - and it holds wherever the type is named: a
// parameter, a field, a local, a cast, a type argument, a construction.
//
// Two things can stand where a type parameter is expected:
//  - a type - `Box<Int>`, `Box<(Sq, Sq)>` - decided by ConstraintEvaluator in
//    every position the type is written;
//  - a type parameter of the code doing the naming, or a type built from one
//    (`Box<U>`, `HashSet<(U, Int)>`), which is only as good as its own declared
//    bounds. Generic code that builds such a value, or calls a bounded function
//    with such a type argument, has to say `where U: Shape` itself. Merely
//    naming `Box<U>` - a parameter's or a field's type - asks nothing.
//
// What a use infers rather than writes - `Box(value)`, `twice(x)`, a member's
// own type parameters - is decided by TypeResolver.
//
// The checker is a struct owning an AstRewriter whose stmt/typeRef/expr hooks
// call back into it.
#include "semantic/bound_checker.h"

#include "base/text.h"
#include "frontend/ast_rewriter.h"
#include "frontend/ast_util.h"
#include "frontend/operators.h"
#include "ir/ir_type.h"
#include "ir/mangling.h"
#include "semantic/constraints.h"

#include <unordered_map>
#include <unordered_set>

namespace azora {
namespace BoundChecker {

namespace {

/** A generic declaration that states bounds on its own parameters. */
struct Bounded {
    std::vector<std::string> typeParams;
    Expr clause;
};

using Scope = OrderedMap<std::string, Bounds::BoundSet>;

/** [a], then what [b] adds, in first-added order. */
Bounds::BoundSet unionOf(const Bounds::BoundSet& a, const Bounds::BoundSet& b) {
    Bounds::BoundSet out = a;
    for (const Bounds::Bound& bound : b.items) out.add(bound);
    return out;
}

/** [base] with [added]'s entries put in order (an existing key keeps its place). */
Scope plus(const Scope& base, const Scope& added) {
    Scope out = base;
    for (const auto& [name, bounds] : added) out.set(name, bounds);
    return out;
}

struct Checker {
    Checker(Arena& arena, const SymbolTable& table, const std::unordered_map<std::string, Bounded>& declared,
            std::unordered_map<std::string, const FuncDecl*> functions, std::unordered_set<std::string> typeNames)
        : arena(arena), table(table), declared(declared), functions(std::move(functions)), typeNames(std::move(typeNames)), walker(arena) {
        walker.onStmt = [this](AstRewriter& self, const Stmt& s) -> Stmt { return stmt(self, s); };
        walker.onTypeRef = [this](AstRewriter& self, const TypeRef& ref) -> TypeRef { return typeRef(self, ref); };
        walker.onExpr = [this](AstRewriter& self, const Expr& e) -> Expr { return expr(self, e); };
    }

    Arena& arena;
    const SymbolTable& table;
    const std::unordered_map<std::string, Bounded>& declared;
    std::unordered_map<std::string, const FuncDecl*> functions;
    /** Every type the program declares by name, aliases included. */
    std::unordered_set<std::string> typeNames;
    AstRewriter walker;
    std::unordered_map<std::string, std::string> unsafeMembers;
    // A parent or a requirement is a bound, not a value of the spec.
    const TypeRefNamed* boundHead = nullptr;

    OrderedSet<std::string> errors;
    /** Applications already reported. */
    std::unordered_set<std::string> violated;
    /** Type parameters in scope -> the specs each is declared to conform to. */
    Scope scope;
    /** The line of the statement being walked, for a type that carries none. */
    int32_t line = 0;

    // -- declarations --------------------------------------------------------------

    void item(const TopLevel& item) {
        line = lineOf(item);
        switch (item.kind()) {
            case TopLevelKind::Func: {
                // A member written without a receiver is lifted out of its `impl`
                // as `Type__member`; it still names the type's parameters.
                const FuncDecl& decl = cast<TopLevelFunc>(item).decl;
                std::optional<std::string> owner = staticOwner(decl.name);
                within(owner ? ownerScope(*owner) : Scope{}, [&] { function(decl); });
                break;
            }
            case TopLevelKind::Impl: {
                const TopLevelImpl& impl = cast<TopLevelImpl>(item);
                within(implScope(impl), [&] {
                    // `impl Holder<Int> for Box` names the type `Holder<Int>`.
                    if (impl.traitName && !impl.traitArgs.empty()) application(*impl.traitName, impl.traitArgs, impl.line, false);
                    for (const TypeRef& arg : impl.traitArgs) walker.typeRef(arg);
                    for (const FuncDecl& method : impl.methods) function(method);
                });
                break;
            }
            case TopLevelKind::Pack: {
                const TopLevelPack& pack = cast<TopLevelPack>(item);
                within(declaredScope(pack.typeParams, pack.whereClause), [&] {
                    for (const PackField& field : pack.fields) {
                        walker.typeRef(field.type);
                        if (field.default_) initialized(field.type, field.default_);
                    }
                });
                break;
            }
            case TopLevelKind::Slot: {
                const TopLevelSlot& slot = cast<TopLevelSlot>(item);
                within(declaredScope(slot.typeParams, slot.whereClause), [&] {
                    for (const SlotVariant& variant : slot.variants) {
                        for (const TypeRef& payload : variant.payloadTypes) walker.typeRef(payload);
                    }
                });
                break;
            }
            case TopLevelKind::Fail: {
                const TopLevelFail& fail = cast<TopLevelFail>(item);
                within(declaredScope(fail.typeParams, fail.whereClause), [&] {
                    for (const std::vector<TypeRef>& payload : fail.variantPayloads) {
                        for (const TypeRef& type : payload) walker.typeRef(type);
                    }
                });
                break;
            }
            case TopLevelKind::Spec: {
                const TopLevelSpec& spec = cast<TopLevelSpec>(item);
                std::vector<std::string> params = spec.typeParams;
                params.insert(params.end(), spec.assocNames.begin(), spec.assocNames.end());
                within(declaredScope(params, spec.whereClause), [&] {
                    for (const TypeRef& parent : spec.parents) bound(parent);
                    for (const TypeRef& required : spec.requires_) bound(required);
                    for (const FuncDecl& method : spec.methods) function(method);
                });
                break;
            }
            case TopLevelKind::TypeAlias: {
                const TopLevelTypeAlias& alias = cast<TopLevelTypeAlias>(item);
                within(declaredScope(alias.typeParams, alias.whereClause), [&] { walker.typeRef(alias.type); });
                break;
            }
            case TopLevelKind::FinDecl: {
                const TopLevelFinDecl& decl = cast<TopLevelFinDecl>(item);
                if (decl.type) walker.typeRef(decl.type);
                initialized(decl.type, decl.initializer);
                break;
            }
            case TopLevelKind::VarDecl: {
                const TopLevelVarDecl& decl = cast<TopLevelVarDecl>(item);
                if (decl.type) walker.typeRef(decl.type);
                initialized(decl.type, decl.initializer);
                break;
            }
            case TopLevelKind::LetDecl: {
                const TopLevelLetDecl& decl = cast<TopLevelLetDecl>(item);
                if (decl.type) walker.typeRef(decl.type);
                initialized(decl.type, decl.initializer);
                break;
            }
            case TopLevelKind::Test:
                walker.stmts(cast<TopLevelTest>(item).body);
                break;
            default:
                break;
        }
    }

    static int32_t lineOf(const TopLevel& item) {
        switch (item.kind()) {
            case TopLevelKind::Func: return cast<TopLevelFunc>(item).decl.line;
            case TopLevelKind::Impl: return cast<TopLevelImpl>(item).line;
            case TopLevelKind::Pack: return cast<TopLevelPack>(item).line;
            case TopLevelKind::Slot: return cast<TopLevelSlot>(item).line;
            case TopLevelKind::Fail: return cast<TopLevelFail>(item).line;
            case TopLevelKind::Spec: return cast<TopLevelSpec>(item).line;
            case TopLevelKind::TypeAlias: return cast<TopLevelTypeAlias>(item).line;
            case TopLevelKind::FinDecl: return cast<TopLevelFinDecl>(item).line;
            case TopLevelKind::VarDecl: return cast<TopLevelVarDecl>(item).line;
            case TopLevelKind::LetDecl: return cast<TopLevelLetDecl>(item).line;
            case TopLevelKind::Test: return cast<TopLevelTest>(item).line;
            default: return 0;
        }
    }

    /**
     * An `impl` names the type's parameters again, in the type's order, so each
     * keeps the bounds the type declared for that position.
     */
    Scope implScope(const TopLevelImpl& item) {
        auto owner = declared.find(item.typeName);
        std::vector<std::string> ownerParams = paramsOf(item.typeName);
        Scope result = ownerScope(item.typeName);
        for (size_t index = 0; index < item.typeParams.size(); index++) {
            const std::string& param = item.typeParams[index];
            if (owner == declared.end() || index >= ownerParams.size()) {
                result.set(param, Bounds::BoundSet{});
            } else {
                result.set(param, Bounds::required(owner->second.clause, ownerParams[index]));
            }
        }
        return result;
    }

    std::vector<std::string> paramsOf(const std::string& type) {
        if (const StructType* s = table.lookupStruct(type)) return s->typeParams;
        if (const SpecSymbol* spec = table.lookupSpec(type)) return spec->typeParams;
        auto it = declared.find(type);
        return it == declared.end() ? std::vector<std::string>{} : it->second.typeParams;
    }

    /**
     * [type]'s own parameters under the names it declared them with, each with
     * its bounds. `impl Clone for HashMap` and `oper[:] HashMap<K, V>&.(…)`
     * write no parameter list of their own and use those names.
     */
    Scope ownerScope(const std::string& type) {
        auto owner = declared.find(type);
        Scope result;
        for (const std::string& param : paramsOf(type)) {
            result.set(param, owner == declared.end() ? Bounds::BoundSet{} : Bounds::required(owner->second.clause, param));
        }
        return result;
    }

    /** The type a lifted member `Type__member` belongs to, when [function] is one. */
    std::optional<std::string> staticOwner(const std::string& function) {
        size_t at = function.rfind("__");
        if (at == std::string::npos) return std::nullopt;
        std::string owner = function.substr(0, at);
        if (owner.empty() || !table.lookupStruct(owner)) return std::nullopt;
        return owner;
    }

    /**
     * [typeParams] with what [clause] requires of each. A member that names a
     * parameter of the type it belongs to keeps the type's bounds for it.
     */
    Scope declaredScope(const std::vector<std::string>& typeParams, const Expr& clause) {
        Scope result;
        for (const std::string& param : typeParams) {
            const Bounds::BoundSet* existing = scope.get(param);
            result.set(param, unionOf(existing ? *existing : Bounds::BoundSet{}, Bounds::required(clause, param)));
        }
        return result;
    }

    /**
     * Whether [name] is a type the program declares or the language provides.
     * A bare name that is neither is a type parameter introduced some way this
     * walk does not model, and nothing is claimed about it.
     */
    bool isDeclaredType(const std::string& name) {
        return IrTypes::isPrimitiveName(name) || typeNames.count(name) != 0 || table.lookupStruct(name) || table.lookupEnum(name) ||
               table.lookupSlot(name) || table.lookupSpec(name) || table.lookupFail(name);
    }

    template <class F>
    void within(const Scope& added, F&& block) {
        Scope saved = scope;
        scope = plus(scope, added);
        struct Restore {
            Checker& self;
            Scope saved;
            ~Restore() { self.scope = std::move(saved); }
        } restore{*this, std::move(saved)};
        block();
    }

    void function(const FuncDecl& decl) {
        int32_t savedLine = line;
        line = decl.line;
        // A member's clause may bound the type's parameters as well as its own
        // (`where T: Shape` in `impl Box<T>`); inside the member, both hold.
        Scope narrowed;
        for (const auto& [param, bounds] : scope) {
            bool own = false;
            for (const std::string& p : decl.typeParams) own = own || p == param;
            if (own) continue;
            Bounds::BoundSet required = Bounds::required(decl.whereClause, param);
            if (required.items.empty()) continue;
            narrowed.set(param, unionOf(bounds, required));
        }
        within(plus(narrowed, declaredScope(decl.typeParams, decl.whereClause)), [&] {
            for (const Param& p : decl.params) walker.param(p);
            if (decl.returnType.isExplicit()) walker.typeRef(decl.returnType.ref);
            // A precompiled body was checked when its package was compiled.
            if (!decl.precompiled) walker.stmts(decl.body);
        });
        line = savedLine;
    }

    // -- the walk ------------------------------------------------------------------

    Stmt stmt(AstRewriter& self, const Stmt& s) {
        int32_t at = azora::lineOf(s);
        if (at > 0) line = at;
        switch (s.kind()) {
            case StmtKind::VarDecl: {
                const StmtVarDecl& d = cast<StmtVarDecl>(s);
                built(d.type, d.initializer);
                break;
            }
            case StmtKind::FinDecl: {
                const StmtFinDecl& d = cast<StmtFinDecl>(s);
                built(d.type, d.initializer);
                break;
            }
            case StmtKind::LetDecl: {
                const StmtLetDecl& d = cast<StmtLetDecl>(s);
                built(d.type, d.initializer);
                break;
            }
            default:
                break;
        }
        return self.baseStmt(s);
    }

    /** [value] stored where [type] is declared: walked, and checked as a build of it when it is `.(…)`. */
    void initialized(const TypeRef& type, const Expr& value) {
        built(type, value);
        walker.expr(value);
    }

    void built(const TypeAnnotation& type, const Expr& value) { built(type.ref, value); }

    /**
     * `.(…)` builds the type its position declares - `var t: Tally<U> = .()`,
     * a field's default - as surely as `Tally<U>()` does.
     */
    void built(const TypeRef& type, const Expr& value) {
        const ExprInferredMember* construct = as<ExprInferredMember>(ungrouped(value));
        if (!construct) return;
        if (!construct->name.empty() || !construct->ctorArgs) return;
        const TypeRef& inner = as<TypeRefNullable>(type) ? cast<TypeRefNullable>(type).inner : type;
        const TypeRefNamed* named = as<TypeRefNamed>(inner);
        if (!named) return;
        if (!named->args.empty()) application(named->name, named->args, construct->line, true);
    }

    void bound(const TypeRef& ref) {
        boundHead = as<TypeRefNamed>(ref);
        walker.typeRef(ref);
        boundHead = nullptr;
    }

    bool returnsSelf(const TypeRef& result) {
        if (!result) return false;
        bool found = false;
        AstRewriter scan(arena);
        scan.onTypeRef = [&](AstRewriter& self, const TypeRef& ref) {
            if (const auto* n = as<TypeRefNamed>(ref); n && n->name == "Self") found = true;
            return found ? ref : self.baseTypeRef(ref);
        };
        scan.typeRef(result);
        return found;
    }

    // A view erases the implementer's type. It can neither select a static
    // member nor determine the concrete Self needed to receive a result.
    std::string unsafeMember(const std::string& name) {
        for (const auto& owner : table.specAndAncestors(name)) {
            const auto* spec = table.lookupSpec(owner);
            if (!spec) continue;
            for (const auto& [member, sig] : spec->methodSigs) {
                // Optional operators (including Index's slice) are not required
                // methods of a view. An implementation can omit them entirely.
                if (Operators::isMember(member)) continue;
                // The inherited bridge clone copies the view with its payload
                // through __isolated. No concrete Self crosses the boundary.
                if (owner != name && spec->isBridge && owner == "Clone" && member == "clone") continue;
                std::string shown = "'" + sourceSymbol(owner) + "." + member + "'";
                if (!sig.receiver) return shown + " is static";
                if (returnsSelf(sig.returnTypeRef)) return shown + " returns '" + toString(sig.returnTypeRef) + "'";
            }
        }
        return {};
    }

    TypeRef typeRef(AstRewriter& self, const TypeRef& ref) {
        if (const TypeRefNamed* named = as<TypeRefNamed>(ref)) {
            if (named != boundHead && !scope.contains(named->name) && table.lookupSpec(named->name)) {
                auto [it, inserted] = unsafeMembers.try_emplace(named->name);
                if (inserted) it->second = unsafeMember(named->name);
                if (!it->second.empty()) {
                    std::string name = sourceSymbol(named->name);
                    errors.add("line " + str(named->line > 0 ? named->line : line) + ": spec '" + name +
                               "' cannot be used as a type because " + it->second + ". Use a type parameter bounded by '" + name + "'");
                }
            }
            if (!named->args.empty()) application(named->name, named->args, named->line > 0 ? named->line : line, false);
        }
        return self.baseTypeRef(ref);
    }

    Expr expr(AstRewriter& self, const Expr& e) {
        int32_t at = azora::lineOf(e);
        if (at > 0) line = at;
        switch (e.kind()) {
            case ExprKind::Call: {
                const ExprCall& call = cast<ExprCall>(e);
                if (!call.receiver && !call.typeArgs.empty()) {
                    // `Box<U>(value)` builds the type `Box<U>`; `twice<U>(x)`
                    // hands `twice` the type argument it wrote.
                    application(call.callee, call.typeArgs, call.line, true);
                    auto callee = functions.find(call.callee);
                    if (callee != functions.end()) passedOn(call, *callee->second);
                }
                break;
            }
            case ExprKind::InferredMember: {
                // `.(…)` builds the type its position expects - a field's default,
                // a binding's declared type - as the resolver decided it.
                if (const ExprCall* call = table.inferredConstructionCall(arena, cast<ExprInferredMember>(e))) {
                    if (!call->typeArgs.empty()) application(call->callee, call->typeArgs, cast<ExprInferredMember>(e).line, true);
                }
                break;
            }
            case ExprKind::Lambda: {
                // A lambda's own type parameters carry no bounds.
                Scope saved = scope;
                Scope added;
                for (const std::string& param : cast<ExprLambda>(e).typeParams) added.set(param, Bounds::BoundSet{});
                scope = plus(scope, added);
                struct Restore {
                    Checker& self;
                    Scope saved;
                    ~Restore() { self.scope = std::move(saved); }
                } restore{*this, std::move(saved)};
                return self.baseExpr(e);
            }
            default:
                break;
        }
        return self.baseExpr(e);
    }

    // -- the checks ----------------------------------------------------------------

    /**
     * `Name<args>`, written at [at]. A type is decided wherever it is written.
     * A type parameter of the surrounding code, or a type built from one,
     * answers only where a value is [builds] built.
     */
    void application(const std::string& name, const std::vector<TypeRef>& args, int32_t at, bool builds) {
        auto found = declared.find(name);
        if (found == declared.end()) return;
        const Bounded& declaration = found->second;
        // A variadic declaration is checked per specialization, where its pack is known.
        if (declaration.typeParams.size() != args.size()) return;
        std::vector<std::string> argTexts;
        for (const TypeRef& arg : args) argTexts.push_back(toString(arg));
        std::string shown = name + "<" + join(argTexts, ",") + ">";
        ConstraintEvaluator::Bindings bindings;
        for (size_t i = 0; i < args.size(); i++) {
            const std::string& param = declaration.typeParams[i];
            const TypeRef& arg = args[i];
            std::optional<std::string> passed = bare(arg);
            if (passed && scope.contains(*passed)) {
                if (builds) requireDeclared(declaration.clause, param, *passed, "'" + param + "' of '" + name + "'", at, zipped(declaration.typeParams, args));
                continue;
            }
            const TypeRefNamed* named = as<TypeRefNamed>(arg);
            if (isHole(arg) || (named && named->name == "Any")) continue;
            if (named && named->args.empty() && !isDeclaredType(named->name)) continue;
            if (std::optional<ConstraintEvaluator::Binding> binding = ConstraintEvaluator::bindingOf(arena, arg)) bindings.set(param, *binding);
        }
        ConstraintEvaluator::Outcome outcome = ConstraintEvaluator::evaluate(arena, declaration.clause, bindings, &table, assumed(args, builds));
        // One combination is one finding, however many places write it.
        if (outcome.kind == ConstraintEvaluator::Outcome::Kind::Violated && violated.insert(shown).second) {
            errors.add("line " + std::to_string(at) + ": '" + shown + "' does not satisfy its 'where' clause: " + outcome.text);
        }
    }

    /** [params] paired with [args], as a map. */
    static OrderedMap<std::string, TypeRef> zipped(const std::vector<std::string>& params, const std::vector<TypeRef>& args) {
        OrderedMap<std::string, TypeRef> out;
        for (size_t i = 0; i < params.size() && i < args.size(); i++) out.set(params[i], args[i]);
        return out;
    }

    /**
     * `twice<U>(x)`, or `twice<(U, Int)>(x)`: a call from generic code that
     * writes one of its own type parameters, or a type built from one, as
     * [callee]'s type argument. A concrete type argument is the resolver's.
     */
    void passedOn(const ExprCall& call, const FuncDecl& callee) {
        if (!callee.whereClause) return;
        const Expr& clause = callee.whereClause;
        if (scope.empty()) return;
        for (size_t i = 0; i < callee.typeParams.size() && i < call.typeArgs.size(); i++) {
            const std::string& param = callee.typeParams[i];
            const TypeRef& arg = call.typeArgs[i];
            if (callee.variadicParam && param == *callee.variadicParam) continue;
            std::optional<std::string> passed = bare(arg);
            if (passed && scope.contains(*passed)) {
                requireDeclared(clause, param, *passed, "'" + param + "' of '" + call.callee + "'", call.line, zipped(callee.typeParams, call.typeArgs));
                continue;
            }
            if (!mentionsScope(arg)) continue;
            std::optional<ConstraintEvaluator::Binding> binding = ConstraintEvaluator::bindingOf(arena, arg);
            if (!binding) continue;
            ConstraintEvaluator::Bindings one;
            one.set(param, *binding);
            ConstraintEvaluator::Outcome outcome = ConstraintEvaluator::evaluate(arena, clause, one, &table, assumed({arg}, true));
            if (outcome.kind == ConstraintEvaluator::Outcome::Kind::Violated) {
                errors.add("line " + std::to_string(call.line) + ": '" + call.callee + "' does not satisfy its 'where' clause here: " + outcome.text);
            }
        }
    }

    /**
     * What the evaluator may assume of the type parameters in scope: where a
     * value is built, their declared bounds; where a type is only named,
     * nothing, so a question about them stays open. A bare name this walk does
     * not know as a type is a parameter it does not model, and stays open too.
     */
    ConstraintEvaluator::Assumed assumed(const std::vector<TypeRef>& args, bool builds) {
        ConstraintEvaluator::Assumed result;
        for (const auto& [param, bounds] : scope) {
            if (builds) {
                result.set(param, Bounds::implied(arena, bounds, table, param).items);
            } else {
                result.set(param, std::nullopt);
            }
        }
        std::function<void(const TypeRef&)> visit = [&](const TypeRef& ref) {
            switch (ref.kind()) {
                case TypeRefKind::Named: {
                    const TypeRefNamed& n = cast<TypeRefNamed>(ref);
                    if (n.args.empty() && !scope.contains(n.name) && !isDeclaredType(n.name)) result.set(n.name, std::nullopt);
                    for (const TypeRef& a : n.args) visit(a);
                    break;
                }
                case TypeRefKind::Reference: visit(cast<TypeRefReference>(ref).inner); break;
                case TypeRefKind::Nullable: visit(cast<TypeRefNullable>(ref).inner); break;
                case TypeRefKind::Pointer: visit(cast<TypeRefPointer>(ref).inner); break;
                case TypeRefKind::Array: visit(cast<TypeRefArray>(ref).element); break;
                case TypeRefKind::Tuple:
                    for (const TypeRef& e : cast<TypeRefTuple>(ref).elements) visit(e);
                    break;
                case TypeRefKind::Function: {
                    const TypeRefFunction& f = cast<TypeRefFunction>(ref);
                    for (const TypeRef& p : f.params) visit(p);
                    visit(f.ret);
                    break;
                }
                default:
                    break;
            }
        };
        for (const TypeRef& arg : args) visit(arg);
        return result;
    }

    bool mentionsScope(const TypeRef& ref) {
        switch (ref.kind()) {
            case TypeRefKind::Named: {
                const TypeRefNamed& n = cast<TypeRefNamed>(ref);
                if (n.args.empty() && scope.contains(n.name)) return true;
                for (const TypeRef& a : n.args) {
                    if (mentionsScope(a)) return true;
                }
                return false;
            }
            case TypeRefKind::Reference: return mentionsScope(cast<TypeRefReference>(ref).inner);
            case TypeRefKind::Nullable: return mentionsScope(cast<TypeRefNullable>(ref).inner);
            case TypeRefKind::Pointer: return mentionsScope(cast<TypeRefPointer>(ref).inner);
            case TypeRefKind::Array: return mentionsScope(cast<TypeRefArray>(ref).element);
            case TypeRefKind::Tuple:
                for (const TypeRef& e : cast<TypeRefTuple>(ref).elements) {
                    if (mentionsScope(e)) return true;
                }
                return false;
            case TypeRefKind::Function: {
                const TypeRefFunction& f = cast<TypeRefFunction>(ref);
                for (const TypeRef& p : f.params) {
                    if (mentionsScope(p)) return true;
                }
                return mentionsScope(f.ret);
            }
            default:
                return false;
        }
    }

    /**
     * [source], a type parameter in scope, is put where [clause] bounds [param]:
     * every spec the clause requires of [param] must be one [source] declares,
     * with the arguments it asks for read through [passed] - what the use puts
     * in each of the declaration's parameters.
     */
    void requireDeclared(const Expr& clause, const std::string& param, const std::string& source, const std::string& what, int32_t at,
                         const OrderedMap<std::string, TypeRef>& passed) {
        const Bounds::BoundSet* declaredBounds = scope.get(source);
        Bounds::BoundSet has = Bounds::implied(arena, declaredBounds ? *declaredBounds : Bounds::BoundSet{}, table, source);
        for (const Bounds::Bound& bound : Bounds::required(clause, param).items) {
            Bounds::Bound spec = Bounds::withDefaults(arena, Bounds::substituted(arena, bound, passed), std::optional<std::string>(source), &table);
            if (Bounds::includes(arena, has.items, spec, &table)) continue;
            std::string shown = Bounds::shown(spec);
            errors.add("line " + std::to_string(at) + ": " + what + " must be " + shown + ", and '" + source +
                       "' is not declared to be; add 'where " + source + ": " + shown + "'");
        }
    }

    /** The name of a type written bare (`T`, `T&`), or none for anything with structure. */
    static std::optional<std::string> bare(const TypeRef& ref) {
        if (const TypeRefNamed* n = as<TypeRefNamed>(ref)) {
            if (n->args.empty() && !n->qualifier && !n->variadic) return n->name;
            return std::nullopt;
        }
        if (const TypeRefReference* r = as<TypeRefReference>(ref)) return bare(r->inner);
        return std::nullopt;
    }

    static const Expr& ungrouped(const Expr& expr) {
        if (const ExprGrouping* g = as<ExprGrouping>(expr)) return ungrouped(g->expr);
        return expr;
    }
};

/** The declarations that may state a bound, as (name, type params, clause). */
const std::string* boundedName(const TopLevel& item, const std::vector<std::string>** typeParams, const Expr** clause) {
    switch (item.kind()) {
        case TopLevelKind::Pack: {
            const TopLevelPack& d = cast<TopLevelPack>(item);
            *typeParams = &d.typeParams;
            *clause = &d.whereClause;
            return &d.name;
        }
        case TopLevelKind::Slot: {
            const TopLevelSlot& d = cast<TopLevelSlot>(item);
            *typeParams = &d.typeParams;
            *clause = &d.whereClause;
            return &d.name;
        }
        case TopLevelKind::Enum: {
            const TopLevelEnum& d = cast<TopLevelEnum>(item);
            *typeParams = &d.typeParams;
            *clause = &d.whereClause;
            return &d.name;
        }
        case TopLevelKind::Fail: {
            const TopLevelFail& d = cast<TopLevelFail>(item);
            *typeParams = &d.typeParams;
            *clause = &d.whereClause;
            return &d.name;
        }
        case TopLevelKind::Spec: {
            const TopLevelSpec& d = cast<TopLevelSpec>(item);
            *typeParams = &d.typeParams;
            *clause = &d.whereClause;
            return &d.name;
        }
        case TopLevelKind::TypeAlias: {
            const TopLevelTypeAlias& d = cast<TopLevelTypeAlias>(item);
            *typeParams = &d.typeParams;
            *clause = &d.whereClause;
            return &d.name;
        }
        default:
            return nullptr;
    }
}

}  // namespace

std::vector<std::string> check(Arena& arena, const Program& program, const SymbolTable& table) {
    std::unordered_map<std::string, Bounded> declared;
    std::unordered_map<std::string, const FuncDecl*> functions;
    std::unordered_set<std::string> overloaded;
    std::unordered_set<std::string> typeNames;
    for (const TopLevel& item : program.items) {
        const std::vector<std::string>* typeParams = nullptr;
        const Expr* clause = nullptr;
        if (const std::string* name = boundedName(item, &typeParams, &clause)) {
            typeNames.insert(*name);
            if (*clause) declared[*name] = Bounded{*typeParams, *clause};
        } else if (const TopLevelFunc* func = as<TopLevelFunc>(item)) {
            if (func->decl.whereClause && !func->decl.typeParams.empty()) {
                // One name, two declarations: which one a call means is the
                // resolver's to say, so neither is assumed here.
                auto [it, inserted] = functions.insert_or_assign(func->decl.name, &func->decl);
                (void)it;
                if (!inserted) overloaded.insert(func->decl.name);
            }
        }
    }
    if (declared.empty() && functions.empty() && table.specs.empty()) return {};
    for (const std::string& name : overloaded) functions.erase(name);
    Checker checker(arena, table, declared, std::move(functions), std::move(typeNames));
    for (const TopLevel& item : program.items) checker.item(item);
    return std::vector<std::string>(checker.errors.begin(), checker.errors.end());
}

}  // namespace BoundChecker
}  // namespace azora
