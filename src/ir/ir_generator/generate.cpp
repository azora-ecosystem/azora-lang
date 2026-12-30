// IrGenerator: types, name scopes, argument binding, generate(),
// the spec dispatch tables and lowerFunction.
#include "ir/ir_generator.h"

#include <algorithm>

#include "base/failure.h"
#include "base/text.h"
#include "frontend/ast_util.h"
#include "frontend/operators.h"
#include "ir/ir_symbol_canonicalizer.h"
#include "ir/mangling.h"
#include "semantic/spec_members.h"
#include "ir/tuple_locals.h"
#include "ir/value_copies.h"
#include "semantic/inline_expansion.h"
#include "semantic/program_passes.h"
#include "semantic/type_function_evaluator.h"

namespace azora {

IrType IrGenerator::resolveType(const TypeRef& ref, const OrderedSet<std::string>& typeParams /*= {}*/) {
    std::unordered_set<std::string> unresolved(typeParams.begin(), typeParams.end());
    IrType type = IrTypes::resolve(arena, TypeFunctionEvaluator::resolve(arena, selfToImplType(ref), typeFunctions, {}, unresolved), typeParams);
    if (notesViews) specsIn(type, viewedSpecs);
    return type;
}

/** `Self` written inside an impl, replaced by the type that impl is on. */
TypeRef IrGenerator::selfToImplType(const TypeRef& ref) {
    if (!currentReceiverType) return ref;
    const std::string& owner = *currentReceiverType;
    switch (ref.kind()) {
        case TypeRefKind::Named: {
            const TypeRefNamed& n = cast<TypeRefNamed>(ref);
            if (n.name == "Self" && n.args.empty()) {
                TypeRefNamed self;
                self.name = owner;
                return make(arena, std::move(self));
            }
            TypeRefNamed c = n;
            for (TypeRef& a : c.args) a = selfToImplType(a);
            return make(arena, std::move(c));
        }
        case TypeRefKind::Array: {
            TypeRefArray c = cast<TypeRefArray>(ref);
            c.element = selfToImplType(c.element);
            return make(arena, std::move(c));
        }
        case TypeRefKind::Nullable: {
            TypeRefNullable c = cast<TypeRefNullable>(ref);
            c.inner = selfToImplType(c.inner);
            return make(arena, std::move(c));
        }
        case TypeRefKind::Reference: {
            TypeRefReference c = cast<TypeRefReference>(ref);
            c.inner = selfToImplType(c.inner);
            return make(arena, std::move(c));
        }
        case TypeRefKind::Pointer: {
            TypeRefPointer c = cast<TypeRefPointer>(ref);
            c.inner = selfToImplType(c.inner);
            return make(arena, std::move(c));
        }
        default:
            return ref;
    }
}

void IrGenerator::pushNameScope() { nameScopes.emplace_back(); }
void IrGenerator::popNameScope() { nameScopes.pop_back(); }

std::vector<IrStmt> IrGenerator::lowerScopedBody(const std::vector<Stmt>& stmts) {
    table.pushScope();
    pushNameScope();
    OrderedSet<std::string> names = reactiveNames;
    OrderedMap<std::string, OrderedSet<std::string>> lazyDependencies = lazyReactiveDependencies;
    struct Restore {
        IrGenerator& self;
        OrderedSet<std::string> names;
        OrderedMap<std::string, OrderedSet<std::string>> lazyDependencies;
        ~Restore() {
            OrderedSet<std::string> kept;
            for (const std::string& n : self.reactiveNames) {
                if (names.contains(n)) kept.add(n);
            }
            self.reactiveNames = std::move(kept);
            self.lazyReactiveDependencies = std::move(lazyDependencies);
            self.popNameScope();
            self.table.popScope();
        }
    } restore{*this, std::move(names), std::move(lazyDependencies)};
    return lowerBody(stmts);
}

/** Register a variable name. If it shadows an outer one, mangle it. */
std::string IrGenerator::registerName(const std::string& name) {
    bool shadows = false;
    for (const auto& scope : nameScopes) shadows = shadows || scope.contains(name);
    // A shadowing binding needs a name of its own; one already carrying the `__`
    // prefix keeps it (prefixing again puts a `__` mid-name).
    std::string mangled;
    if (!shadows) mangled = name;
    else if (startsWith(name, "__")) mangled = name + "_" + std::to_string(mangledCounter++);
    else mangled = "__" + name + std::to_string(mangledCounter++);
    nameScopes.back().set(name, mangled);
    caughtErrors.remove(mangled);
    return mangled;
}

/**
 * Register a local binding. A name already declared in this function gets a
 * name of its own, as a shadowing one does: what a `defer` does with the
 * earlier local, its release included, runs as the function ends, when this
 * one has been bound too.
 */
std::string IrGenerator::registerLocal(const std::string& name) {
    if (localNames.add(name)) return registerName(name);
    for (const auto& scope : nameScopes) {
        if (scope.contains(name)) return registerName(name);
    }
    std::string mangled = startsWith(name, "__") ? name + "_" + std::to_string(mangledCounter++) : "__" + name + std::to_string(mangledCounter++);
    nameScopes.back().set(name, mangled);
    return mangled;
}

/** Look up the mangled name for a variable in the current scope chain. */
std::string IrGenerator::resolveName(const std::string& name) {
    for (size_t i = nameScopes.size(); i-- > 0;) {
        if (const std::string* m = nameScopes[i].get(name)) return *m;
    }
    return name;  // global - no mangling
}

/** Look up the mangled name for a variable skipping [depth] scopes. */
std::string IrGenerator::resolveUpperName(const std::string& name, int32_t depth) {
    int64_t startIndex = (int64_t)nameScopes.size() - 1 - depth;
    if (startIndex < 0) return name;  // global
    for (int64_t i = startIndex; i >= 0; i--) {
        if (const std::string* m = nameScopes[(size_t)i].get(name)) return *m;
    }
    return name;  // global
}

std::vector<IrExpr> IrGenerator::contextualArguments(const IrTypeFunction& type, int32_t explicitCount) {
    int64_t explicitReceivers = std::max<int64_t>(0, (int64_t)explicitCount - (int64_t)type.params.size());
    std::vector<IrType> missing;
    for (size_t i = (size_t)std::min<int64_t>(explicitReceivers, (int64_t)type.receivers.size()); i < type.receivers.size(); i++) {
        missing.push_back(type.receivers[i]);
    }
    if (missing.empty()) return {};
    std::vector<IrExpr> available;
    for (size_t f = contextualValues.size(); f-- > 0;) {
        for (const IrExpr& v : contextualValues[f].values) available.push_back(v);
    }
    OrderedSet<int32_t> used;
    std::vector<IrExpr> out;
    for (const IrType& expected : missing) {
        std::optional<size_t> index;
        for (size_t i = 0; i < available.size(); i++) {
            IrType t = typeOf(available[i]);
            if (!used.contains((int32_t)i) && (irEquals(t, expected) || irIs<IrTypeAny>(t) || irIs<IrTypeAny>(expected))) {
                index = i;
                break;
            }
        }
        if (!index) fail("missing contextual receiver " + toString(expected) + " after semantic validation");
        used.add((int32_t)*index);
        out.push_back(available[*index]);
    }
    return out;
}

/**
 * Maps mixed named and positional arguments onto declared slot [names]: a
 * named argument takes its own slot; a positional one fills the leftmost slot
 * no name has claimed. A slot no argument supplied is none.
 */
std::vector<Expr> IrGenerator::mapNamedArguments(const std::vector<Expr>& args, const std::vector<std::string>& names) {
    std::vector<Expr> slots(names.size());
    for (const Expr& argument : args) {
        const ExprNamedArg* named = as<ExprNamedArg>(argument);
        if (!named) continue;
        for (size_t i = 0; i < names.size(); i++) {
            if (names[i] == named->name) {
                slots[i] = named->value;
                break;
            }
        }
    }
    size_t next = 0;
    for (const Expr& argument : args) {
        if (is<ExprNamedArg>(argument)) continue;
        while (next < slots.size() && slots[next]) next++;
        if (next < slots.size()) slots[next] = argument;
    }
    return slots;
}

/**
 * Positional arguments for [func], with every gap in [slots] replaced by that
 * parameter's default. Filling stops at the first gap that has none.
 */
std::vector<IrExpr> IrGenerator::fillArgumentGaps(const std::vector<Expr>& slots, const FunctionSymbol& func, const std::string& callee,
                                                  const std::function<OrderedMap<std::string, IrExpr>()>& drops, int32_t selfOffset /*= 0*/) {
    std::vector<IrExpr> filled;
    for (size_t index = 0; index < slots.size(); index++) {
        if (slots[index]) {
            filled.push_back(lowerExpr(slots[index]));
            continue;
        }
        size_t parameter = index + (size_t)selfOffset;
        // The declaration in the current AST is the authority when both exist.
        Expr defaultValue;
        auto declared = [&](const std::string& name) -> Expr {
            auto it = functionDecls.find(name);
            if (it == functionDecls.end() || parameter >= it->second->params.size()) return Expr{};
            return it->second->params[parameter].defaultValue;
        };
        defaultValue = declared(func.name);
        if (!defaultValue) defaultValue = declared(callee);
        if (!defaultValue) {
            if (const Expr* d = func.defaults.get((int32_t)parameter)) defaultValue = *d;
        }
        if (!defaultValue) return filled;
        filled.push_back(lowerDefaultArgument(defaultValue, func, parameter, drops()));
    }
    return filled;
}

std::vector<IrExpr> IrGenerator::lowerMethodArguments(const std::vector<Expr>& rawArgs, const FunctionSymbol& func, const std::string& mangled,
                                                      const std::function<OrderedMap<std::string, IrExpr>()>& drops) {
    // A member may read receivers from the block the call sits in. They lead the written arguments.
    if (func.contextualParams > 0) {
        int32_t cp = func.contextualParams;
        std::vector<IrExpr> fromScope;
        for (size_t i = 1; i < (size_t)(1 + cp) && i < func.params.size(); i++) {
            const auto& [name, t] = func.params[i];
            IrExpr value = contextualValueOf(t);
            if (!value) fail("no '" + toString(t) + "' in scope for '" + mangled + "' receiver '" + name + "'");
            fromScope.push_back(value);
        }
        FunctionSymbol rest = func;
        rest.params.clear();
        rest.params.push_back(func.params[0]);
        for (size_t i = 1 + (size_t)cp; i < func.params.size(); i++) rest.params.push_back(func.params[i]);
        if (!func.paramNames.empty()) {
            rest.paramNames.clear();
            rest.paramNames.push_back(func.paramNames[0]);
            for (size_t i = 1 + (size_t)cp; i < func.paramNames.size(); i++) rest.paramNames.push_back(func.paramNames[i]);
        }
        rest.defaults = {};
        for (const auto& [i, e] : func.defaults) {
            if (i > cp) rest.defaults.set(i - cp, e);
        }
        rest.contextualParams = 0;
        std::vector<IrExpr> tail = lowerMethodArguments(rawArgs, rest, mangled, drops);
        fromScope.insert(fromScope.end(), tail.begin(), tail.end());
        return fromScope;
    }
    size_t declared = func.params.size() - 1;
    std::vector<Expr> supplied = bindTrailingLambda(rawArgs, func.params, 1);
    bool named = false;
    for (const Expr& a : supplied) named = named || is<ExprNamedArg>(a);
    // [func] has the parameter types the receiver's type arguments give; the member's own code holds what it declares.
    const FunctionSymbol* declaring = table.lookupFunction(mangled);
    size_t skipped = declaring && declaring->params.size() >= func.params.size() ? declaring->params.size() - func.params.size() : 0;
    auto coerced = [&](size_t i, const IrExpr& value) -> IrExpr {
        if (i + 1 >= func.params.size()) return value;
        IrExpr widened = coerceToFloat(value, func.params[i + 1].second);
        size_t slot = i + 1 + skipped;
        return declaring && slot < declaring->params.size() ? seenAsBound(widened, declaring->params[slot].second, func.params[i + 1].second) : widened;
    };
    if (!named && (supplied.size() == declared || func.defaults.empty() || func.isVariadic)) {
        std::vector<IrExpr> out;
        for (size_t i = 0; i < supplied.size(); i++) out.push_back(coerced(i, lowerExpr(supplied[i])));
        return out;
    }
    std::vector<Expr> slots;
    if (named) {
        std::vector<std::string> names;
        for (size_t i = 1; i < func.params.size(); i++) names.push_back(func.params[i].first);
        slots = mapNamedArguments(supplied, names);
    } else {
        slots = supplied;
        while (slots.size() < declared) slots.push_back(Expr{});
    }
    std::vector<IrExpr> filled = fillArgumentGaps(slots, func, mangled, drops, 1);
    for (size_t i = 0; i < filled.size(); i++) filled[i] = coerced(i, filled[i]);
    return filled;
}

/**
 * [args] with a trailing lambda moved onto the last parameter - the same rule
 * the resolver applies.
 */
std::vector<Expr> IrGenerator::bindTrailingLambda(const std::vector<Expr>& args, const std::vector<IrParam>& params, int32_t offset) {
    int64_t declared = (int64_t)params.size() - offset;
    if ((int64_t)args.size() >= declared || args.empty()) return args;
    const ExprLambda* lambda = as<ExprLambda>(args.back());
    if (!lambda) return args;
    // The name may already be taken by an explicit `body:` argument.
    for (const Expr& a : args) {
        const ExprNamedArg* n = as<ExprNamedArg>(a);
        if (n && n->name == params.back().first) return args;
    }
    if (!irIs<IrTypeFunction>(params.back().second)) return args;
    std::vector<Expr> out(args.begin(), args.end() - 1);
    out.push_back(make(arena, ExprNamedArg{params.back().first, args.back(), lambda->line, lambda->column}));
    return out;
}

/** The method-table key a primitive receiver uses (`impl Int { … }`). */
std::optional<std::string> IrGenerator::primitiveOwnerName(const IrType& type) {
    IrType primitives[] = {IrTypes::intType(),  IrTypes::uintType(),   IrTypes::longType(), IrTypes::ulongType(),  IrTypes::byteType(),
                           IrTypes::ubyteType(), IrTypes::shortType(), IrTypes::ushortType(), IrTypes::cent(),     IrTypes::ucent(),
                           IrTypes::half(),      IrTypes::floatType(),  IrTypes::doubleType(), IrTypes::quad(),     IrTypes::string(),
                           IrTypes::charType(),  IrTypes::boolean()};
    for (const IrType& p : primitives) {
        if (irEquals(type, p)) return toString(type);
    }
    return std::nullopt;
}

OrderedSet<std::string> IrGenerator::dependencyNames(const Expr& expr) {
    switch (expr.kind()) {
        case ExprKind::Identifier: return OrderedSet<std::string>{cast<ExprIdentifier>(expr).name};
        case ExprKind::Grouping: return dependencyNames(cast<ExprGrouping>(expr).expr);
        case ExprKind::Member: return dependencyNames(cast<ExprMember>(expr).target);
        case ExprKind::SafeMember: return dependencyNames(cast<ExprSafeMember>(expr).target);
        case ExprKind::Index: return dependencyNames(cast<ExprIndex>(expr).target);
        case ExprKind::TupleAccess: return dependencyNames(cast<ExprTupleAccess>(expr).target);
        default: return {};
    }
}

OrderedSet<std::string> IrGenerator::referencedNames(const std::vector<IrStmt>& body) {
    OrderedSet<std::string> names;
    for (const IrStmt& s : body) collectReferencedNames(s, names);
    return names;
}

void IrGenerator::registerLazyReactiveDependencies(const std::string& name, const IrExpr& initializer) {
    OrderedSet<std::string> referenced;
    collectReferencedNames(initializer, referenced);
    OrderedSet<std::string> reactive;
    for (const std::string& n : reactiveNames) reactive.add(resolveName(n));
    OrderedSet<std::string> dependencies;
    for (const std::string& r : referenced) {
        if (reactive.contains(r)) dependencies.add(r);
    }
    for (const std::string& r : referenced) {
        if (const OrderedSet<std::string>* lazy = lazyReactiveDependencies.get(r)) {
            for (const std::string& d : *lazy) dependencies.add(d);
        }
    }
    lazyReactiveDependencies.set(name, dependencies);
}

OrderedSet<std::string> IrGenerator::automaticEffectDependencies(const std::vector<IrStmt>& body) {
    OrderedSet<std::string> referenced = referencedNames(body);
    OrderedSet<std::string> reactive;
    for (const std::string& n : reactiveNames) reactive.add(resolveName(n));
    OrderedSet<std::string> out;
    for (const std::string& r : referenced) {
        if (reactive.contains(r)) out.add(r);
    }
    for (const std::string& r : referenced) {
        if (const OrderedSet<std::string>* lazy = lazyReactiveDependencies.get(r)) {
            for (const std::string& d : *lazy) out.add(d);
        }
    }
    return out;
}

void IrGenerator::collectReferencedNames(const IrStmt& stmt, OrderedSet<std::string>& names) {
    auto all = [&](const std::vector<IrStmt>& body) {
        for (const IrStmt& s : body) collectReferencedNames(s, names);
    };
    auto ex = [&](const IrExpr& e) { collectReferencedNames(e, names); };
    switch (stmt.kind()) {
        case IrStmtKind::None: break;
        case IrStmtKind::VarDecl: ex(cast<IrStmtVarDecl>(stmt).initializer); break;
        case IrStmtKind::FinDecl: ex(cast<IrStmtFinDecl>(stmt).initializer); break;
        case IrStmtKind::LetDecl: ex(cast<IrStmtLetDecl>(stmt).initializer); break;
        case IrStmtKind::Assignment: ex(cast<IrStmtAssignment>(stmt).value); break;
        case IrStmtKind::Exchange:
            ex(cast<IrStmtExchange>(stmt).left);
            ex(cast<IrStmtExchange>(stmt).right);
            break;
        case IrStmtKind::IndexAssign: {
            const IrStmtIndexAssign& s = cast<IrStmtIndexAssign>(stmt);
            ex(s.target);
            ex(s.index);
            ex(s.value);
            break;
        }
        case IrStmtKind::MemberAssign:
            ex(cast<IrStmtMemberAssign>(stmt).target);
            ex(cast<IrStmtMemberAssign>(stmt).value);
            break;
        case IrStmtKind::Return: {
            const IrStmtReturn& s = cast<IrStmtReturn>(stmt);
            if (s.value) ex(s.value);
            break;
        }
        case IrStmtKind::ExprStmt: ex(cast<IrStmtExprStmt>(stmt).expr); break;
        case IrStmtKind::If: {
            const IrStmtIf& s = cast<IrStmtIf>(stmt);
            ex(s.condition);
            all(s.thenBranch);
            if (s.elseBranch) all(*s.elseBranch);
            break;
        }
        case IrStmtKind::Scope: all(cast<IrStmtScope>(stmt).body); break;
        case IrStmtKind::Assert:
            ex(cast<IrStmtAssert>(stmt).condition);
            ex(cast<IrStmtAssert>(stmt).message);
            break;
        case IrStmtKind::Trace:
            ex(cast<IrStmtTrace>(stmt).level);
            ex(cast<IrStmtTrace>(stmt).message);
            break;
        case IrStmtKind::While:
            ex(cast<IrStmtWhile>(stmt).condition);
            all(cast<IrStmtWhile>(stmt).body);
            break;
        case IrStmtKind::For: {
            const IrStmtFor& s = cast<IrStmtFor>(stmt);
            ex(s.start);
            ex(s.end);
            if (s.step) ex(s.step);
            all(s.body);
            break;
        }
        case IrStmtKind::ForEach:
            ex(cast<IrStmtForEach>(stmt).iterable);
            all(cast<IrStmtForEach>(stmt).body);
            break;
        case IrStmtKind::Loop: all(cast<IrStmtLoop>(stmt).body); break;
        case IrStmtKind::When: {
            const IrStmtWhen& s = cast<IrStmtWhen>(stmt);
            ex(s.scrutinee);
            for (const IrWhenBranch& b : s.branches) {
                for (const IrExpr& p : b.patterns) ex(p);
                all(b.body);
            }
            if (s.elseBranch) all(*s.elseBranch);
            break;
        }
        case IrStmtKind::Throw: ex(cast<IrStmtThrow>(stmt).value); break;
        case IrStmtKind::Try: {
            const IrStmtTry& s = cast<IrStmtTry>(stmt);
            all(s.body);
            if (s.catchBody) all(*s.catchBody);
            break;
        }
        case IrStmtKind::Defer: all(cast<IrStmtDefer>(stmt).body); break;
        case IrStmtKind::Effect: all(cast<IrStmtEffect>(stmt).body); break;
        case IrStmtKind::Yield: ex(cast<IrStmtYield>(stmt).value); break;
        case IrStmtKind::Break:
        case IrStmtKind::Continue:
            break;
    }
}

void IrGenerator::collectReferencedNames(const IrExpr& expr, OrderedSet<std::string>& names) {
    auto ex = [&](const IrExpr& e) { collectReferencedNames(e, names); };
    auto all = [&](const std::vector<IrExpr>& items) {
        for (const IrExpr& e : items) ex(e);
    };
    switch (expr.kind()) {
        case IrExprKind::None: break;
        case IrExprKind::Var: names.add(cast<IrExprVar>(expr).name); break;
        case IrExprKind::Binary:
            ex(cast<IrExprBinary>(expr).left);
            ex(cast<IrExprBinary>(expr).right);
            break;
        case IrExprKind::Unary: ex(cast<IrExprUnary>(expr).operand); break;
        case IrExprKind::IncDec: ex(IrExpr(cast<IrExprIncDec>(expr).target)); break;
        case IrExprKind::Call: {
            const IrExprCall& e = cast<IrExprCall>(expr);
            if (e.receiver) ex(e.receiver);
            all(e.args);
            break;
        }
        case IrExprKind::ArrayLiteral: all(cast<IrExprArrayLiteral>(expr).elements); break;
        case IrExprKind::MapLit:
            for (const auto& [k, v] : cast<IrExprMapLit>(expr).entries) {
                ex(k);
                ex(v);
            }
            break;
        case IrExprKind::SetLit: all(cast<IrExprSetLit>(expr).elements); break;
        case IrExprKind::Index:
            ex(cast<IrExprIndex>(expr).target);
            ex(cast<IrExprIndex>(expr).index);
            break;
        case IrExprKind::Member: ex(cast<IrExprMember>(expr).target); break;
        case IrExprKind::MethodCall:
            ex(cast<IrExprMethodCall>(expr).target);
            all(cast<IrExprMethodCall>(expr).args);
            break;
        case IrExprKind::StructCtor: all(cast<IrExprStructCtor>(expr).args); break;
        case IrExprKind::StringTemplate:
            for (const IrTemplatePart& part : cast<IrExprStringTemplate>(expr).parts) {
                if (!part.isLiteral) ex(part.expr);
            }
            break;
        case IrExprKind::TupleLit: all(cast<IrExprTupleLit>(expr).elements); break;
        case IrExprKind::VariantLit: all(cast<IrExprVariantLit>(expr).elements); break;
        case IrExprKind::TupleAccess: ex(cast<IrExprTupleAccess>(expr).target); break;
        case IrExprKind::CatchExpr:
            ex(cast<IrExprCatchExpr>(expr).expr);
            ex(cast<IrExprCatchExpr>(expr).fallback);
            break;
        case IrExprKind::IfExpr: {
            const IrExprIfExpr& e = cast<IrExprIfExpr>(expr);
            ex(e.condition);
            ex(e.thenExpr);
            ex(e.elseExpr);
            break;
        }
        case IrExprKind::NumCast: ex(cast<IrExprNumCast>(expr).value); break;
        case IrExprKind::EnumToString: ex(cast<IrExprEnumToString>(expr).value); break;
        case IrExprKind::Lambda: break;
        case IrExprKind::Await: ex(cast<IrExprAwait>(expr).value); break;
        case IrExprKind::Spread: ex(cast<IrExprSpread>(expr).array); break;
        case IrExprKind::IntLiteral:
        case IrExprKind::DoubleLiteral:
        case IrExprKind::StringLiteral:
        case IrExprKind::EnumLiteral:
        case IrExprKind::BoolLiteral:
        case IrExprKind::CharLiteral:
        case IrExprKind::UnitLiteral:
        case IrExprKind::SlotPattern:
            break;
    }
}

std::vector<IrStmt> IrGenerator::lowerEffectStatements(const std::vector<Stmt>& body) { return lowerScopedBody(body); }

/** The last generate()'s witness descriptors, in descriptor order, with what each is used for. */
std::vector<std::pair<IrType, OrderedSet<std::string>>> IrGenerator::witnessTable() {
    std::vector<std::pair<IrType, OrderedSet<std::string>>> out;
    int32_t id = 0;
    for (const auto& [key, type] : witnessTypes) {
        auto it = witnessNeeds.find(id);
        out.emplace_back(type, it == witnessNeeds.end() ? OrderedSet<std::string>{} : it->second);
        id++;
    }
    return out;
}

/** The dispatch functions (as lowered) the last generate()'s code calls. */
OrderedSet<std::string> IrGenerator::witnessDispatcherNames() { return witnessDispatchers; }

namespace {

/** [name] with every unit outside `[A-Za-z0-9_]` replaced by `_`. */
std::string sanitizedTestName(const std::string& name) {
    std::string out;
    size_t i = 0;
    while (i < name.size()) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x80) {
            out += (std::isalnum(c) || c == '_') ? (char)c : '_';
            i++;
            continue;
        }
        // A non-ASCII code point: one `_` per UTF-16 unit it takes.
        size_t length = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2;
        out += length == 4 ? "__" : "_";
        i += length;
    }
    return out;
}

std::vector<std::string> methodNames(const std::vector<FuncDecl>& methods) {
    std::vector<std::string> out;
    for (const FuncDecl& m : methods) out.push_back(m.name);
    return out;
}

}  // namespace

IrProgram IrGenerator::generate(const Program& program) {
    ctorOverloadedTypes.clear();
    for (const TopLevel& item : program.items) {
        if (const TopLevelImpl* impl = as<TopLevelImpl>(item); impl && ctorCount(methodNames(impl->methods)) > 1) ctorOverloadedTypes.add(impl->typeName);
    }
    typeFunctions = program.typeFunctions;
    functionDecls.clear();
    for (const TopLevel& item : program.items) {
        if (const TopLevelFunc* f = as<TopLevelFunc>(item)) functionDecls[f->decl.name] = &f->decl;
    }
    initWitnesses(program);
    generatedTraceFunctions.clear();
    generatedFillFunctions.clear();
    safeMembers.clear();
    generatedRenderFunctions.clear();
    traceLambdaIndices.clear();
    knownEnumValues.clear();
    currentTraceOwner = std::nullopt;
    contextualValues.clear();
    nameScopes.clear();
    localNames = {};
    mangledCounter = 0;
    pushNameScope();  // global scope

    // Register global names.
    constantLiterals.clear();
    for (const TopLevel& item : program.items) {
        if (const TopLevelFinDecl* d = as<TopLevelFinDecl>(item)) {
            if (d->threadlocal) nameScopes.back().set(d->name, "__tl__" + d->name);
            else registerName(d->name);
        } else if (const TopLevelVarDecl* v = as<TopLevelVarDecl>(item)) {
            if (v->threadlocal) nameScopes.back().set(v->name, "__tl__" + v->name);
            else registerName(v->name);
        } else if (const TopLevelLetDecl* l = as<TopLevelLetDecl>(item)) {
            registerName(l->name);
        } else if (const TopLevelBridge* b = as<TopLevelBridge>(item)) {
            for (const BridgeValue& value : b->values) nameScopes.back().set(value.name, value.foreignName ? *value.foreignName : value.name);
        }
        if (std::optional<std::pair<std::string, IrExpr>> constant = literalConstant(item)) constantLiterals.set(constant->first, constant->second);
    }

    // Register import aliases in the global name scope so `import Scope.Item` resolves.
    for (const auto& [alias, real] : table.aliasMap) nameScopes.back().set(alias, real);

    std::vector<const TopLevelTest*> sourceTests;
    for (const TopLevel& item : program.items) {
        if (const TopLevelTest* t = as<TopLevelTest>(item)) sourceTests.push_back(t);
    }
    bool hasAllTest = false;
    for (const TopLevelTest* t : sourceTests) hasAllTest = hasAllTest || t->method == TestMethod::All;

    auto lowerTestBody = [&](const std::string& name, const std::vector<Stmt>& body) {
        std::optional<std::string> previousOwner = currentTraceOwner;
        currentTraceOwner = "test_" + sanitizedTestName(name);
        knownEnumValues.clear();
        table.pushScope();
        pushNameScope();
        struct Restore {
            IrGenerator& self;
            std::optional<std::string> previousOwner;
            ~Restore() {
                self.popNameScope();
                self.table.popScope();
                self.currentTraceOwner = previousOwner;
            }
        } restore{*this, previousOwner};
        return lowerBody(body);
    };

    // A library's declarations are lowered like the program's own and marked.
    auto fromLibrary = [&](const TopLevelImpl& impl) { return impl.declaringModule && impl.declaringModule != program.moduleName; };
    auto ownedBy = [](IrFunction f, bool library) {
        if (library) f.isLibrary = true;
        return f;
    };
    auto func = [&](IrFunction f) -> IrTopLevel { return make(arena, IrTopLevelFunc{std::move(f)}); };

    // An `inline` function of concrete types is one a call may need as it is: its body is
    // more than an expression, so a call written inside one keeps calling it.
    inlineFunctions.clear();
    calledInlineFunctions = {};
    auto standsAlone = [](const FuncDecl& decl) {
        return decl.isInline && !decl.body.empty() && decl.typeParams.empty() && !decl.variadicParam &&
               std::none_of(decl.params.begin(), decl.params.end(), [](const Param& p) { return InlineCallables::isInlineParam(p); });
    };
    for (const TopLevel& item : program.items) {
        const TopLevelFunc* f = as<TopLevelFunc>(item);
        // Defer erased bodies with typed copies too. Only an actual
        // unspecialized call needs one, and lowering an unused body would
        // register descriptors with missing type arguments.
        if (!f || (!standsAlone(f->decl) && !table.copiedFunctions.contains(f->decl.name))) continue;
        bool library = program.injectedNames.contains(f->decl.name);
        inlineFunctions.emplace(f->decl.name, [this, decl = &f->decl, library, ownedBy] { return ownedBy(lowerFunction(*decl), library); });
    }
    auto lowerMember = [this](const std::string& owner, const FuncDecl& method) {
        std::optional<std::string> saved = std::exchange(currentReceiverType, owner);
        struct Restore {
            IrGenerator& self;
            std::optional<std::string>& saved;
            ~Restore() { self.currentReceiverType = std::move(saved); }
        } restore{*this, saved};
        return lowerMethod(owner, method);
    };
    // So does a member with typed copies, but for those no call names: what a spec asks for, a `ctor` and a `dtor`.
    OrderedSet<std::string> asked;
    for (const TraitConformance& conformance : table.allConformances()) {
        for (const std::string& spec : table.specAndAncestors(conformance.contractName)) {
            const SpecSymbol* declared = table.lookupSpec(spec);
            if (!declared) continue;
            for (const auto& [member, _] : declared->methodSigs) {
                if (std::optional<std::string> function = table.lookupMethod(conformance.typeName, member)) asked.add(*function);
            }
        }
    }
    notesViews = std::any_of(asked.begin(), asked.end(), [&](const std::string& symbol) { return table.copiedFunctions.contains(symbol); });
    viewedSpecs = {};
    for (const TopLevel& item : program.items) {
        const TopLevelImpl* impl = as<TopLevelImpl>(item);
        if (!impl || impl->isBridge || impl->traitName) continue;
        for (const FuncDecl& method : impl->methods) {
            std::string symbol = memberSymbol(impl->typeName, method, false);
            if (method.name == "ctor" || method.name == "dtor" || asked.contains(symbol) || !table.copiedFunctions.contains(symbol)) continue;
            bool library = fromLibrary(*impl);
            inlineFunctions.emplace(symbol, [lowerMember, owner = &impl->typeName, method = &method, library, ownedBy] {
                return ownedBy(lowerMember(*owner, *method), library);
            });
        }
    }

    // Lower top-level items in source order to preserve interleaving.
    std::vector<IrTopLevel> items;
    for (const TopLevel& item : program.items) {
        switch (item.kind()) {
            case TopLevelKind::Func: {
                // Legacy runtime intrinsics with ordinary stdlib declarations stay out of IR;
                // only the library's placeholder is dropped.
                const FuncDecl& decl = cast<TopLevelFunc>(item).decl;
                bool library = program.injectedNames.contains(decl.name);
                bool placeholder = library && Intrinsics::isRuntime(decl.name);
                if (!decl.isInline && !placeholder && !inlineFunctions.count(decl.name)) items.push_back(func(ownedBy(lowerFunction(decl), library)));
                break;
            }
            case TopLevelKind::FinDecl: {
                const TopLevelFinDecl& d = cast<TopLevelFinDecl>(item);
                IrExpr init = lowerGlobalInitializer(d.initializer, d.type);
                IrType type = d.type ? resolveType(d.type) : typeOf(init);
                std::string irName = d.threadlocal ? "__tl__" + d.name : d.name;
                items.push_back(make(arena, IrTopLevelGlobal{make(arena, IrStmtFinDecl{irName, type, init}), std::nullopt}));
                break;
            }
            case TopLevelKind::LetDecl: {
                const TopLevelLetDecl& d = cast<TopLevelLetDecl>(item);
                IrExpr init = lowerGlobalInitializer(d.initializer, d.type);
                IrType type = d.type ? resolveType(d.type) : typeOf(init);
                items.push_back(make(arena, IrTopLevelGlobal{make(arena, IrStmtLetDecl{d.name, type, init}), std::nullopt}));
                break;
            }
            case TopLevelKind::VarDecl: {
                const TopLevelVarDecl& d = cast<TopLevelVarDecl>(item);
                IrExpr init = lowerGlobalInitializer(d.initializer, d.type);
                IrType type = d.type ? resolveType(d.type) : typeOf(init);
                std::string irName = d.threadlocal ? "__tl__" + d.name : d.name;
                items.push_back(make(arena, IrTopLevelGlobal{make(arena, IrStmtVarDecl{irName, type, init}), std::nullopt}));
                break;
            }
            case TopLevelKind::Test: {
                const TopLevelTest& t = cast<TopLevelTest>(item);
                if (hasAllTest && t.method == TestMethod::This) break;
                if (t.method == TestMethod::All) {
                    std::vector<IrStmt> body = lowerTestBody(t.name, t.body);
                    // Each gathered body keeps the name of the test it came from.
                    for (const TopLevelTest* child : sourceTests) {
                        if (child->method != TestMethod::This) continue;
                        body.push_back(make(arena, IrStmtScope{lowerTestBody(child->name, child->body), child->name}));
                    }
                    items.push_back(make(arena, IrTopLevelTest{t.name, std::move(body), t.method}));
                } else {
                    items.push_back(make(arena, IrTopLevelTest{t.name, lowerTestBody(t.name, t.body), t.method}));
                }
                break;
            }
            case TopLevelKind::Enum: {
                const TopLevelEnum& e = cast<TopLevelEnum>(item);
                items.push_back(make(arena, IrTopLevelEnum{e.name, e.variants}));
                break;
            }
            case TopLevelKind::Pack: {
                // `bridge pack X` - a compiler-provided type; no struct is emitted.
                const TopLevelPack& p = cast<TopLevelPack>(item);
                if (p.isBridge) break;
                OrderedSet<std::string> tpSet;
                for (const std::string& tp : p.typeParams) tpSet.add(tp);
                std::vector<IrField> fields;
                for (const PackField& f : p.fields) {
                    fields.push_back(IrField{f.name, resolveType(f.type, tpSet), f.mutable_, !lentRef(f.type), IrTypes::resolve(arena, f.type)});
                }
                std::vector<int32_t> slots;
                for (const PackField& f : p.fields) {
                    const TypeRefNamed* n = as<TypeRefNamed>(f.type);
                    std::string fieldTypeName = n ? n->name : "";
                    int32_t slot = -1;
                    for (size_t i = 0; i < p.typeParams.size(); i++) {
                        if (p.typeParams[i] == fieldTypeName) {
                            slot = (int32_t)i;
                            break;
                        }
                    }
                    slots.push_back(slot);
                }
                // Only the IR layout has the drop descriptors (drops.cpp).
                if (auto dropped = packDropParams.find(p.name); dropped != packDropParams.end()) {
                    for (const std::string& param : dropped->second) {
                        fields.push_back(IrField{OwnershipCleanup::dropField(param), IrTypes::intType(), false, false, IrTypes::intType()});
                        slots.push_back(-1);
                    }
                }
                const std::string* ns = program.scopeTypeNamespaces.get(p.name);
                items.push_back(make(arena, IrTopLevelStruct{p.name, std::move(fields), ns ? std::optional<std::string>(*ns) : std::nullopt,
                                                             p.typeParams, std::move(slots), p.isUnion}));
                break;
            }
            case TopLevelKind::Solo: {
                const TopLevelSolo& s = cast<TopLevelSolo>(item);
                std::vector<IrField> fields;
                for (const PackField& f : s.fields) fields.push_back(IrField{f.name, resolveType(f.type), f.mutable_, !lentRef(f.type), IrType{}});
                const std::string* ns = program.scopeTypeNamespaces.get(s.name);
                items.push_back(make(arena, IrTopLevelStruct{s.name, std::move(fields), ns ? std::optional<std::string>(*ns) : std::nullopt}));
                // Lower methods as free functions Name_method (like impl); the receiver type is in scope.
                for (const FuncDecl& method : s.methods) {
                    // One with a type parameter was expanded where it was called.
                    if (expandsWithItsTypes(method)) continue;
                    std::optional<std::string> saved = currentReceiverType;
                    currentReceiverType = s.name;
                    struct Restore {
                        IrGenerator& self;
                        std::optional<std::string> saved;
                        ~Restore() { self.currentReceiverType = saved; }
                    } restore{*this, saved};
                    items.push_back(func(lowerMethod(s.name, method)));
                }
                break;
            }
            case TopLevelKind::Impl: {
                const TopLevelImpl& impl = cast<TopLevelImpl>(item);
                if (impl.isBridge) break;
                for (const FuncDecl& method : impl.methods) {
                    // One with a type parameter was expanded where it was called.
                    if (expandsWithItsTypes(method)) continue;
                    if (inlineFunctions.count(memberSymbol(impl.typeName, method, ctorOverloadedTypes.contains(impl.typeName)))) continue;
                    items.push_back(func(ownedBy(lowerMember(impl.typeName, method), fromLibrary(impl))));
                }
                break;
            }
            default:
                break;  // Inline constructs already resolved by CTCE
        }
    }

    // A declared `ctor` builds the value it is a member of: each gets a factory that
    // allocates with field defaults, runs the ctor against the fresh value, and hands it back.
    for (const TopLevel& item : program.items) {
        const TopLevelImpl* impl = as<TopLevelImpl>(item);
        if (!impl) continue;
        const StructType* structType = table.lookupStruct(impl->typeName);
        bool ctorOverloaded = ctorCount(methodNames(impl->methods)) > 1;
        for (const FuncDecl& ctor : impl->methods) {
            if (ctor.name != "ctor" || ctor.params.empty()) continue;
            if (!structType) continue;
            IrType type = named(impl->typeName);
            std::vector<IrParam> params;
            for (const Param& p : ctor.params) params.emplace_back(p.name, resolveType(p.type));
            std::vector<IrExpr> fieldDefaults;
            std::vector<std::string> fieldNames;
            for (const StructField& f : structType->fields) {
                fieldNames.push_back(f.name);
                fieldDefaults.push_back(f.default_ ? coerceToFloat(lowerExpr(f.default_), f.type) : defaultValueForType(f.type));
            }
            // One factory, taking every parameter; a default is filled at the call site.
            int32_t arity = (int32_t)ctor.params.size() - std::min<int32_t>(ctor.contextualParams, (int32_t)ctor.params.size());
            // A pack with a `Hash`/`Equal`/`Order` bound keeps its descriptors in hidden fields, and one
            // that stores a type parameter its drop descriptors: the call builds the value, knowing them.
            bool bounded = packWitnessBounds.count(impl->typeName) != 0 || packDropParams.count(impl->typeName) != 0;
            std::vector<IrParam> taken;
            if (bounded) taken.emplace_back("__self", type);
            taken.insert(taken.end(), params.begin(), params.end());
            // Each argument is handed on once; one the factory owns moves into the ctor.
            std::optional<int32_t> variadic = variadicIndex(ctor.params, params);
            std::vector<IrExpr> filled;
            for (size_t i = 0; i < params.size(); i++) {
                const auto& [name, t] = params[i];
                IrExpr value = var(name, t);
                bool ownedType = irIs<IrTypeArray>(t) || (irIs<IrTypeTuple>(t) && hasOwner(t));
                if (const IrTypeNamed* n = irAs<IrTypeNamed>(t)) {
                    const StructType* st = table.lookupStruct(n->name);
                    ownedType = st && !st->isBridge;
                }
                bool owned = ctor.params[i].modifier == ParamModifier::NONE && (!variadic || (int32_t)i != *variadic) && ownedType;
                filled.push_back(owned ? call("__take", {value}, t) : value);
            }
            // A ctor that declared a return type yields that value; `ctor .(…) ?! E` declares only its errors.
            TypeRef declaredRef = ctor.returnType.ref;
            bool failsOnly = false;
            if (const TypeRefFailable* failable = as<TypeRefFailable>(declaredRef)) {
                const TypeRefNamed* ok = as<TypeRefNamed>(failable->ok);
                failsOnly = ok && ok->name == "Unit" && ok->synthesized;
            }
            IrType declared = !failsOnly && declaredRef ? resolveType(declaredRef) : IrType{};
            std::vector<IrExpr> callArgs{var("__self", type)};
            callArgs.insert(callArgs.end(), filled.begin(), filled.end());
            // A ctor's bound on the type's parameter takes a descriptor the
            // construction passes after the arguments; the factory hands it on.
            if (auto mw = memberWitnesses.find({impl->typeName, witnessMemberKey(impl->typeName, ctor)}); mw != memberWitnesses.end()) {
                int32_t i = 0;
                for (const MemberWitness& witness : mw->second) {
                    if (!witness.passed) continue;
                    std::string slot = "__member_witness_" + std::to_string(i++);
                    taken.emplace_back(slot, IrTypes::intType());
                    callArgs.push_back(var(slot, IrTypes::intType()));
                }
            }
            IrExprCall* ctorCall = make(arena, IrExprCall{ctorSymbol(impl->typeName, arity, ctor.isRepeated, ctorOverloaded), callArgs,
                                                         declared ? declared : IrTypes::unit(), IrExpr{}});
            IrStmtVarDecl* fresh = make(arena, IrStmtVarDecl{"__self", type, make(arena, IrExprStructCtor{impl->typeName, fieldNames, fieldDefaults, type}),
                                                             std::nullopt, true, false, true});
            IrExprVar* self = make(arena, IrExprVar{"__self", type});
            std::vector<IrStmt> body;
            if (declared && bounded) {
                IrExprCall rebased = *ctorCall;
                rebased.args[0] = var("__constructed", type);
                body = ctorResultBody(make(arena, IrStmtVarDecl{"__constructed", type, call("__take", {IrExpr(self)}, type), std::nullopt, true, false, true}),
                                      &cast<IrExprVar>(var("__constructed", type)), make(arena, std::move(rebased)), declared);
            } else if (declared) {
                body = ctorResultBody(fresh, self, ctorCall, declared);
            } else if (bounded) {
                body = {make(arena, IrStmtExprStmt{ctorCall}), make(arena, IrStmtReturn{call("__take", {IrExpr(self)}, type)})};
            } else {
                body = {fresh, make(arena, IrStmtExprStmt{ctorCall}), make(arena, IrStmtReturn{self})};
            }
            IrFunction factory;
            factory.name = ctorFactorySymbol(impl->typeName, arity, ctor.isRepeated);
            factory.params = taken;
            factory.returnType = declared ? declared : type;
            factory.body = std::move(body);
            factory.isLibrary = fromLibrary(*impl);
            factory.isFailable = is<TypeRefFailable>(declaredRef);
            // The factory hands each argument on in the mode the ctor declared it.
            for (size_t i = 0; i < ctor.params.size(); i++) {
                if (ctor.params[i].modifier != ParamModifier::NONE) factory.refParams.add(bounded ? (int32_t)i + 1 : (int32_t)i);
                if (lentRef(ctor.params[i].type)) factory.shownParams.add(bounded ? (int32_t)i + 1 : (int32_t)i);
            }
            if (variadic) factory.variadicParam = bounded ? *variadic + 1 : *variadic;
            factory.fillsFirst = bounded;
            items.push_back(func(std::move(factory)));
        }
    }

    // `ctor .()` takes no argument: `Type()` builds the value and passes it here.
    for (const TopLevel& item : program.items) {
        const TopLevelImpl* impl = as<TopLevelImpl>(item);
        if (!impl) continue;
        if (impl->isBridge || !table.lookupStruct(impl->typeName)) continue;
        const FuncDecl* sourceCtor = nullptr;
        for (const FuncDecl& m : impl->methods) {
            if (m.name == "ctor" && m.params.empty()) {
                sourceCtor = &m;
                break;
            }
        }
        if (!sourceCtor) continue;
        std::optional<std::string> ctor = receiverOnlyCtorSymbol(impl->typeName, table);
        if (!ctor) continue;
        IrType declared = sourceCtor->returnType.isExplicit() ? resolveType(sourceCtor->returnType.ref) : IrType{};
        IrType type = named(impl->typeName);
        IrExprVar* self = make(arena, IrExprVar{"__self", type});
        IrExpr run = call(*ctor, {IrExpr(self)}, table.lookupFunction(*ctor)->returnType);
        IrFunction f;
        f.name = ctorRunSymbol(impl->typeName);
        f.params = {{"__self", type}};
        f.fillsFirst = true;
        f.returnType = declared ? declared : type;
        if (declared) {
            f.body = ctorResultBody(make(arena, IrStmtVarDecl{"__constructed", type, IrExpr(self), std::nullopt, true, false, true}),
                                   &cast<IrExprVar>(var("__constructed", type)), run, declared);
        } else {
            f.body = {make(arena, IrStmtExprStmt{run}), make(arena, IrStmtReturn{IrExpr(self)})};
        }
        f.isLibrary = fromLibrary(*impl);
        items.push_back(func(std::move(f)));
    }

    // Last of the functions, once every call is known: one may call another.
    size_t nextCalled = 0;
    auto lowerCalled = [&] {
        for (; nextCalled < calledInlineFunctions.size(); nextCalled++) {
            std::string name = calledInlineFunctions.items[nextCalled];
            items.push_back(func(inlineFunctions.at(name)()));
        }
    };
    lowerCalled();

    // Extern declarations for `bridge` (FFI) function signatures.
    for (const TopLevel& item : program.items) {
        const TopLevelBridge* bridge = as<TopLevelBridge>(item);
        if (!bridge) continue;
        for (const BridgeSig& sig : bridge->funcs) {
            std::vector<IrParam> params;
            OrderedSet<int32_t> refParams;
            for (const Param& p : sig.params) {
                if (p.modifier != ParamModifier::NONE) refParams.add((int32_t)params.size());
                params.emplace_back(p.name, resolveType(p.type));
            }
            items.push_back(make(arena, IrTopLevelExtern{sig.name, std::move(params), resolveType(sig.returnType), isForeign(*bridge), std::move(refParams)}));
        }
        for (const BridgeValue& value : bridge->values) {
            std::string irName = value.foreignName ? *value.foreignName : value.name;
            IrExpr init = lowerExpr(value.initializer);
            IrType type = resolveType(value.type);
            IrStmt declaration;
            if (value.mutable_) declaration = make(arena, IrStmtVarDecl{irName, type, init});
            else if (value.isLet) declaration = make(arena, IrStmtLetDecl{irName, type, init});
            else declaration = make(arena, IrStmtFinDecl{irName, type, init});
            items.push_back(make(arena, IrTopLevelGlobal{declaration, irName}));
        }
    }

    // Last, once every use has registered the types its descriptors name.
    std::vector<IrTopLevel> dispatchers = witnessDispatchFunctions();
    size_t described = witnessesDescribed();
    lowerCalled();
    // A valued enum's helpers, which may compare tuples.
    std::vector<IrTopLevel> enumHelpers = enumValueFunctions();
    std::vector<IrTopLevel> questions = typeQuestionFunctions();
    // And after those, whose bodies may compare or hash a tuple too.
    std::vector<IrTopLevel> helpers = structuralFunctions();
    // A helper may call an operator given descriptors (a pack's own `==`), which the dispatchers then describe.
    while (witnessesDescribed() != described) {
        dispatchers = witnessDispatchFunctions();
        described = witnessesDescribed();
        lowerCalled();
        for (const IrTopLevel& t : structuralFunctions()) helpers.push_back(t);
    }
    for (const std::vector<IrTopLevel>* built : {&dispatchers, &enumHelpers, &questions, &helpers}) items.insert(items.end(), built->begin(), built->end());

    // Source order, item for item.
    IrProgram lowered;
    lowered.moduleName = program.moduleName;
    for (const IrFunction& f : generatedFillFunctions) lowered.items.push_back(func(f));
    for (const auto& [key, f] : safeMembers) lowered.items.push_back(func(f));
    for (const IrFunction& f : generatedTraceFunctions) lowered.items.push_back(func(f));
    for (const auto& [n, f] : generatedRenderFunctions) lowered.items.push_back(func(f));
    for (const IrTopLevel& t : items) lowered.items.push_back(t);
    lowered.specTables = buildSpecTables(lowered.items);
    for (const TopLevel& item : program.items) {
        if (const TopLevelSlot* s = as<TopLevelSlot>(item)) {
            lowered.ownedSlots.add(s->name);
            lowered.variants.push_back(variantShape(*s));
        }
    }
    bool clones = witnessDispatchers.contains("__witness_clone");
    for (size_t id = 0; id < witnessTypes.size(); id++) {
        const IrType& type = witnessTypes.entries[id].second;
        auto needs = witnessNeeds.find((int32_t)id);
        if (needs == witnessNeeds.end() || !needs->second.contains(Witnesses::DROP) || !table.isClonable(type)) continue;
        // One the dispatcher has a branch for already.
        if (clones && needs->second.contains(Witnesses::CLONE)) continue;
        lowered.described.emplace_back((int32_t)id, type);
    }
    auto copied = [this](const IrType& type) { return copiedByValue(type); };
    // A value the checker made the caller give away when it was passed by value.
    bool lattice = table.conformsTo("Int", "Copy");
    auto transferred = [this, lattice, copied, &lowered](const IrType& given) {
        const IrTypeNullable* optional = irAs<IrTypeNullable>(given);
        const IrType& type = optional ? optional->inner : given;
        if (irIs<IrTypeArray>(type)) return true;
        if (irIs<IrTypeTuple>(type)) return lattice && !copied(type);
        if (const IrTypeNamed* n = irAs<IrTypeNamed>(type)) {
            const std::string& name = declaredTypeName(n->name);
            const StructType* st = table.lookupStruct(name);
            bool block = (st && !st->isBridge) || lowered.ownedSlots.contains(name);
            return lattice && block && !copied(type);
        }
        return false;
    };
    refuseWideLiterals(lowered);
    functionNames.clear();
    declaredTypes.clear();
    // The passes see canonical names (one from a module the program does not
    // import itself carries its namespace); the symbol table knows each function
    // and each type by the name it had before.
    IrProgram canonical = IrSymbolCanonicalizer::canonicalize(arena, lowered, program.scopeTypeNamespaces, &functionNames, &declaredTypes);
    OrderedMap<std::string, std::string> declaredNames;
    for (const auto& [before, after] : functionNames.entries) declaredNames.set(after, before);
    auto returnsBorrow = [this, declaredNames](const std::string& name) {
        const std::string* declared = declaredNames.get(name);
        const FunctionSymbol* f = table.lookupFunction(declared ? *declared : name);
        return borrowedRef(f ? f->returnTypeRef : TypeRef{});
    };
    for (IrTopLevel& item : canonical.items) {
        const IrTopLevelFunc* f = as<IrTopLevelFunc>(item);
        if (!f || !returnsBorrow(f->function.name)) continue;
        IrTopLevelFunc lending = *f;
        lending.function.lendsResult = true;
        item = make(arena, std::move(lending));
    }
    canonical.ownsTuples = lattice;
    canonical = TupleLocals::split(arena, canonical, returnsBorrow, copied, lattice);
    SpecViews views(canonical, interfaceViews, open);
    IrProgram owned = OwnershipCleanup::lower(
        arena, canonical, views, returnsBorrow, transferred, copied,
        [this, declaredNames](const std::string& name) {
            const std::string* declared = declaredNames.get(name);
            const FunctionSymbol* f = table.lookupFunction(declared ? *declared : name);
            return f && f->isVariadic;
        },
        interfaceOwnership, [this](const OwnershipCleanup::Facts& facts) { ownershipFacts = facts; });
    ValueCopies::Lowered lowering = ValueCopies::lower(arena, owned, copied, copyFacts());
    if (lowering.described) {
        // Separately compiled code leaves the dispatcher to its program, which must then cover the same types.
        witnessDispatchers.add("__witness_clone");
        for (const auto& [id, type] : lowered.described) witnessNeeds[id].add(Witnesses::CLONE);
    }
    return lowering.program;
}

/**
 * Whether a by-value use of a [type] makes a copy of it, which its new owner
 * frees: a `Copy` pack or variant enum, a tuple of such and plain data, and
 * any of these that may be missing.
 */
bool IrGenerator::copiedByValue(const IrType& type) {
    if (const IrTypeNullable* optional = irAs<IrTypeNullable>(type)) return copiedByValue(optional->inner);
    if (const IrTypeTuple* tuple = irAs<IrTypeTuple>(type)) {
        return table.conformsTo("Int", "Copy") &&
               std::all_of(tuple->elements.begin(), tuple->elements.end(), [&](const IrType& part) { return copiedPart(part); });
    }
    const IrTypeNamed* n = irAs<IrTypeNamed>(type);
    if (!n) return false;
    const std::string& name = declaredTypeName(n->name);
    if (table.lookupSlot(name) && !table.lookupFail(name)) return table.conformsTo(name, "Copy");
    const StructType* st = table.lookupStruct(name);
    return st && !st->isBridge && !table.lookupEnum(name) && !table.lookupFail(name) && table.conformsTo(name, "Copy");
}

/** Whether storing a place of [type] copies what it holds, or what it may hold: one copied by value, or a closure. */
bool IrGenerator::copiedWhereStored(const IrType& type) {
    const IrTypeNullable* optional = irAs<IrTypeNullable>(type);
    return copiedByValue(type) || isClosure(optional ? optional->inner : type);
}

/** What the type the passes know as [name] was declared as, which is how the symbol table knows it. */
const std::string& IrGenerator::declaredTypeName(const std::string& name) const {
    const std::string* declared = declaredTypes.get(name);
    return declared ? *declared : name;
}

/** Whether a tuple with a part of [type] can be copied: the part is plain data, or copied when it is used by value. */
bool IrGenerator::copiedPart(const IrType& type) {
    if (const IrTypeNullable* optional = irAs<IrTypeNullable>(type)) return copiedPart(optional->inner);
    switch (type.kind()) {
        case IrTypeKind::Any:
        case IrTypeKind::Array:
        case IrTypeKind::Set:
        case IrTypeKind::Map:
        case IrTypeKind::Task:
        case IrTypeKind::Variant: return false;
        case IrTypeKind::Tuple: return copiedByValue(type);
        case IrTypeKind::Named: {
            const std::string& name = declaredTypeName(irCast<IrTypeNamed>(type).name);
            return table.lookupEnum(name) || table.lookupFail(name) || table.conformsTo(name, "Copy");
        }
        default: return true;
    }
}

/** What the pass that copies values asks of the program besides its code. */
ValueCopies::Facts IrGenerator::copyFacts() {
    ValueCopies::Facts facts;
    for (const auto& [member, witnesses] : memberWitnesses) {
        if (member.second != "clone") continue;
        std::optional<std::string> declared = table.lookupMethod(member.first, "clone");
        if (!declared) continue;
        std::vector<std::string> params;
        for (const MemberWitness& witness : witnesses) {
            if (witness.passed) params.push_back(witness.param.value_or(""));
        }
        const std::string* canonical = functionNames.get(*declared);
        facts.cloners.set(canonical ? *canonical : *declared, params);
    }
    facts.specs = interfaceCopiedSpecs;
    return facts;
}

/** Adds the specs [type] mentions to [found]. */
void IrGenerator::specsIn(const IrType& type, OrderedSet<std::string>& found) {
    if (const IrTypeNamed* named = irAs<IrTypeNamed>(type)) {
        if (table.lookupSpec(named->name)) found.add(named->name);
        for (const IrType& argument : named->args) specsIn(argument, found);
    } else if (const IrTypeNullable* optional = irAs<IrTypeNullable>(type)) {
        specsIn(optional->inner, found);
    } else if (const IrTypeArray* array = irAs<IrTypeArray>(type)) {
        specsIn(array->element, found);
    } else if (const IrTypePointer* pointer = irAs<IrTypePointer>(type)) {
        specsIn(pointer->inner, found);
    } else if (const IrTypeSet* set = irAs<IrTypeSet>(type)) {
        specsIn(set->element, found);
    } else if (const IrTypeMap* map = irAs<IrTypeMap>(type)) {
        specsIn(map->key, found);
        specsIn(map->value, found);
    } else if (const IrTypeTask* task = irAs<IrTypeTask>(type)) {
        specsIn(task->result, found);
    } else if (const IrTypeTuple* tuple = irAs<IrTypeTuple>(type)) {
        for (const IrType& element : tuple->elements) specsIn(element, found);
    } else if (const IrTypeFunction* function = irAs<IrTypeFunction>(type)) {
        for (const IrType& param : function->params) specsIn(param, found);
        for (const IrType& receiver : function->receivers) specsIn(receiver, found);
        specsIn(function->ret, found);
    }
}

/**
 * A dynamic-dispatch table for every spec with at least one concrete `pack`
 * implementer whose `impl` methods all resolve to real functions, and for every
 * one a function takes or answers or a pack holds in [items], though nothing here
 * implements it yet: a package is compiled before the program that does.
 *
 * A generic pack whose member computes with its `T` has a copy of it for every
 * type it is called at. The one body for all of them is only for a view of the
 * pack as the spec, so without such a view the pack is left out.
 */
std::vector<IrSpecTable> IrGenerator::buildSpecTables(const std::vector<IrTopLevel>& items) {
    OrderedMap<std::string, std::vector<const TraitConformance*>> bySpec;
    for (const TraitConformance& c : table.allConformances()) {
        if (!c.isDecorator) bySpec.getOrPut(c.contractName, {}).push_back(&c);
    }
    OrderedSet<std::string> mentioned;
    for (const IrTopLevel& item : items) {
        if (const IrTopLevelFunc* f = as<IrTopLevelFunc>(item)) {
            for (const IrParam& p : f->function.params) specsIn(p.second, mentioned);
            specsIn(f->function.returnType, mentioned);
        } else if (const IrTopLevelStruct* s = as<IrTopLevelStruct>(item)) {
            for (const IrField& field : s->fields) specsIn(field.type, mentioned);
        }
    }
    for (const std::string& name : mentioned) bySpec.getOrPut(name, {});
    auto unviewed = [&](const std::string& spec, const std::string& function) {
        return table.copiedFunctions.contains(function) && !mentioned.contains(spec) && !viewedSpecs.contains(spec);
    };
    std::vector<IrSpecTable> tables;
    for (const auto& [specName, confs] : bySpec) {
        if (!table.lookupSpec(specName)) continue;
        // A spec dispatches what it inherits as well as what it declares; nearest declaration wins.
        OrderedMap<std::string, IrSpecMethod> callableByName;
        OrderedMap<std::string, IrSpecMethod> propertyByName;
        for (const std::string& ancestorName : table.specAndAncestors(specName)) {
            const SpecSymbol* ancestor = table.lookupSpec(ancestorName);
            if (!ancestor) continue;
            // `clone` copies a value as the pack it is, whether or not the pack writes one (see ValueCopies).
            if (ancestorName == Witnesses::CLONE && ancestorName != specName) continue;
            for (const auto& [methodName, sig] : ancestor->methodSigs) {
                if (callableByName.contains(methodName) || propertyByName.contains(methodName)) continue;
                bool failable = sig.returnTypeRef && is<TypeRefFailable>(sig.returnTypeRef);
                std::string owner = sig.owner.empty() ? ancestorName : sig.owner;
                if (sig.isProperty && !specMemberWitnesses.count({owner, methodName})) {
                    propertyByName.set(methodName, IrSpecMethod{.name = methodName, .returnType = sig.returnType, .lendsResult = borrowedRef(sig.returnTypeRef),
                                                                .isFailable = failable});
                } else {
                    // Descriptors for the member's bounds on its spec's parameters follow the written arguments.
                    std::vector<IrType> paramTypes = sig.paramTypes;
                    auto it = specMemberWitnesses.find({owner, methodName});
                    if (it != specMemberWitnesses.end()) {
                        for (size_t i = 0; i < it->second.size(); i++) paramTypes.push_back(IrTypes::intType());
                    }
                    callableByName.set(methodName, IrSpecMethod{methodName, paramTypes, sig.returnType, placesAmong(paramTypes, sig.exclusiveParams),
                                                                borrowedRef(sig.returnTypeRef), sig.receiver == ParamModifier::EXCLUSIVE, failable});
                }
            }
        }
        // A view selects its slot before the concrete receiver type is erased.
        auto slotsFor = [&](const auto& byName) {
            std::vector<IrSpecMethod> result;
            for (const auto& [name, method] : byName) {
                result.push_back(method);
                if (Operators::isMember(name) && !startsWith(name, "oper[")) continue;
                OrderedSet<std::string> slots;
                for (const auto* c : confs) {
                    if (table.lookupMethod(c->typeName, name)) continue;
                    if (const auto* members = table.methods.get(c->typeName)) {
                        for (const auto& entry : *members) {
                            if (startsWith(entry.first, name + "@")) slots.add(entry.first);
                        }
                    }
                }
                for (const auto& slot : slots) {
                    IrSpecMethod specialized = method;
                    specialized.name = slot;
                    result.push_back(std::move(specialized));
                }
            }
            return result;
        };
        auto callable = slotsFor(callableByName);
        auto properties = slotsFor(propertyByName);
        std::vector<IrSpecMethod> methods = callable;
        methods.insert(methods.end(), properties.begin(), properties.end());
        if (methods.empty()) continue;
        std::vector<IrSpecImpl> impls;
        OrderedSet<std::string> typeNames;
        for (const TraitConformance* c : confs) typeNames.add(c->typeName);
        for (const std::string& typeName : typeNames) {
            // Dynamic dispatch boxes a concrete value behind a fat pointer, which needs a struct.
            const StructType* st = table.lookupStruct(typeName);
            if (!st || st->isBridge) continue;
            OrderedMap<std::string, std::string> methodFuncs;
            bool complete = true;
            for (const IrSpecMethod& m : callable) {
                std::optional<std::string> fn = table.lookupMethod(typeName, m.name);
                if (!fn && contains(m.name, '@')) {
                    for (const auto* c : confs) {
                        if (c->typeName != typeName) continue;
                        std::string key = c->typeArgs.empty() ? "Int" : toString(c->typeArgs.front());
                        if (key == substringAfter(m.name, "@")) fn = table.lookupMethod(typeName, substringBefore(m.name, "@"));
                    }
                }
                if (fn) {
                    methodFuncs.set(m.name, *fn);
                } else if (!Operators::isMember(m.name) && !contains(m.name, '@') && !SpecMembers::overloaded(table, typeName, m.name)) {
                    // A type writes the operators it has; a spec's other members, all of them.
                    complete = false;
                    break;
                }
            }
            if (!complete) continue;
            for (const IrSpecMethod& p : properties) {
                if (std::optional<std::string> fn = table.lookupMethod(typeName, p.name)) methodFuncs.set(p.name, *fn);
            }
            if (std::any_of(methodFuncs.begin(), methodFuncs.end(), [&](const auto& entry) { return unviewed(specName, entry.second); })) continue;
            impls.push_back(IrSpecImpl{typeName, methodFuncs});
        }
        if (!impls.empty() || mentioned.contains(specName)) tables.push_back(IrSpecTable{specName, methods, impls});
    }
    return tables;
}

IrFunction IrGenerator::lowerFunction(const FuncDecl& func) {
    const FunctionSymbol* symbol = table.lookupFunction(func.name);
    if (!symbol) failWith(FailureKind::NullPointer, "null");
    std::optional<std::string> previousOwner = currentTraceOwner;
    OrderedSet<std::string> previousTypeParams = currentGenericTypeParams;
    currentTraceOwner = func.name;
    currentGenericTypeParams = {};
    for (const std::string& tp : func.typeParams) currentGenericTypeParams.add(tp);
    knownEnumValues.clear();
    OrderedSet<std::string> savedLocalNames = localNames;
    localNames = {};
    // Borrowed parameters are passed by reference, and so are lent ones: the
    // caller keeps the value, and whatever the callee leaves there goes back.
    OrderedSet<int32_t> refParams;
    for (size_t i = 0; i < func.params.size(); i++) {
        if (func.params[i].modifier != ParamModifier::NONE || func.params[i].returnsOwnership) refParams.add((int32_t)i);
    }
    table.pushScope();
    pushNameScope();
    OrderedSet<std::string> savedReactiveNames = reactiveNames;
    OrderedMap<std::string, OrderedSet<std::string>> savedLazyDependencies = lazyReactiveDependencies;
    reactiveNames.clear();
    lazyReactiveDependencies.clear();

    std::vector<IrParam> mangledParams;
    for (const auto& [name, type] : symbol->params) {
        std::string mangled = registerName(name);
        VariableSymbol v;
        v.name = name;
        v.type = type;
        // One not lent for writing is never rebound, so a test that it is not null holds for what follows.
        v.mutable_ = std::any_of(func.params.begin(), func.params.end(), [&](const Param& p) { return p.name == name && p.modifier == ParamModifier::EXCLUSIVE; });
        table.defineVariable(v);
        mangledParams.emplace_back(mangled, type);
    }
    // A bounded type parameter's descriptor follows the written parameters.
    OrderedMap<std::string, OrderedSet<std::string>> bounds;
    if (auto it = functionWitnessBounds.find(func.name); it != functionWitnessBounds.end()) bounds = it->second;
    std::vector<IrParam> witnessParams;
    OrderedMap<std::string, IrExpr> sources;
    for (const auto& [param, specs] : bounds) {
        std::string slot = Witnesses::slot(param);
        std::string mangled = registerName(slot);
        VariableSymbol v;
        v.name = slot;
        v.type = IrTypes::intType();
        v.mutable_ = false;
        table.defineVariable(v);
        witnessParams.emplace_back(mangled, IrTypes::intType());
        sources.set(param, var(mangled, IrTypes::intType()));
    }
    // So does each type parameter's drop descriptor, after the witnesses.
    std::vector<IrParam> dropParams;
    OrderedMap<std::string, IrExpr> drops;
    if (auto it = functionDropParams.find(func.name); it != functionDropParams.end()) {
        for (const std::string& param : it->second) {
            std::string slot = OwnershipCleanup::dropField(param);
            std::string mangled = registerName(slot);
            VariableSymbol v;
            v.name = slot;
            v.type = IrTypes::intType();
            v.mutable_ = false;
            table.defineVariable(v);
            dropParams.emplace_back(mangled, IrTypes::intType());
            drops.set(param, var(mangled, IrTypes::intType()));
        }
    }
    OrderedMap<std::string, OrderedSet<std::string>> scopeBounds = bounds;
    if (func.variadicParam) {
        OrderedMap<std::string, OrderedSet<std::string>> declared = Witnesses::bounds(func.whereClause, func.typeParams);
        if (const OrderedSet<std::string>* b = declared.get(*func.variadicParam)) scopeBounds.set(*func.variadicParam, *b);
    }
    // A parameter holding a bounded pack carries the descriptors of the type arguments it was built at.
    std::vector<const Param*> carriers;
    if (func.extensionReceiver) carriers.push_back(&*func.extensionReceiver);
    for (const Param& p : func.params) carriers.push_back(&p);
    for (const Param* param : carriers) {
        const TypeRefNamed* namedRef = as<TypeRefNamed>(stripRef(param->type));
        if (!namedRef) continue;
        auto packBounds = packWitnessBounds.find(namedRef->name);
        if (packBounds == packWitnessBounds.end()) continue;
        std::vector<std::string> packParams;
        if (auto pp = packTypeParams.find(namedRef->name); pp != packTypeParams.end()) packParams = pp->second;
        for (const auto& [packParam, specs] : packBounds->second) {
            int64_t at = -1;
            for (size_t i = 0; i < packParams.size(); i++) {
                if (packParams[i] == packParam) {
                    at = (int64_t)i;
                    break;
                }
            }
            if (at < 0 || (size_t)at >= namedRef->args.size()) continue;
            const TypeRefNamed* arg = as<TypeRefNamed>(namedRef->args[(size_t)at]);
            if (!arg) continue;
            bool typeParam = false;
            for (const std::string& tp : func.typeParams) typeParam = typeParam || tp == arg->name;
            if (!arg->args.empty() || !typeParam || scopeBounds.contains(arg->name)) continue;
            IrExpr holder = var(resolveName(param->name), named(namedRef->name));
            sources.set(arg->name, make(arena, IrExprMember{holder, Witnesses::slot(packParam), IrTypes::intType()}));
            scopeBounds.set(arg->name, specs);
        }
    }

    std::vector<IrStmt> body;
    {
        struct Restore {
            IrGenerator& self;
            OrderedSet<std::string> savedReactiveNames;
            OrderedMap<std::string, OrderedSet<std::string>> savedLazyDependencies;
            std::optional<std::string> previousOwner;
            OrderedSet<std::string> previousTypeParams;
            OrderedSet<std::string> savedLocalNames;
            ~Restore() {
                self.reactiveNames = std::move(savedReactiveNames);
                self.lazyReactiveDependencies = std::move(savedLazyDependencies);
                self.popNameScope();
                self.table.popScope();
                self.currentTraceOwner = previousOwner;
                self.currentGenericTypeParams = std::move(previousTypeParams);
                self.localNames = std::move(savedLocalNames);
            }
        } restore{*this, savedReactiveNames, savedLazyDependencies, previousOwner, previousTypeParams, savedLocalNames};
        // A precompiled function keeps its signature and leaves its code to the package interface.
        if (!func.precompiled) {
            OrderedSet<std::string> typeParams;
            for (const std::string& tp : func.typeParams) typeParams.add(tp);
            OrderedMap<std::string, TypeRef> refs;
            for (const Param& p : func.params) refs.set(p.name, p.type);
            drops = dropSourcesOf(func, func.typeParams, drops);
            body = inWitnessScope(scopeBounds, sources, typeParams, refs, func.returnType.ref, [&] {
                includeRequirements(func.typeParams, func.whereClause);
                OrderedMap<std::string, IrExpr> outer = std::exchange(dropSources, drops);
                struct Back {
                    IrGenerator& self;
                    OrderedMap<std::string, IrExpr>& outer;
                    ~Back() { self.dropSources = std::move(outer); }
                } back{*this, outer};
                std::vector<IrStmt> out = ownCopies(symbol->name);
                std::vector<IrStmt> lowered = lowerBody(func.body);
                out.insert(out.end(), lowered.begin(), lowered.end());
                return out;
            });
        }
    }

    IrFunction out;
    out.name = func.name;
    out.params = mangledParams;
    out.params.insert(out.params.end(), witnessParams.begin(), witnessParams.end());
    out.params.insert(out.params.end(), dropParams.begin(), dropParams.end());
    out.heldParams = heldTypeParams(func, *symbol, drops);
    out.returnType = symbol->returnType;
    out.body = std::move(body);
    out.refParams = refParams;
    // A task borrowing a writable place must be awaited at the call. Run
    // it inline with the ordinary place ABI so no task keeps a caller slot.
    out.isTask = func.isTask && symbol->exclusiveParams.empty();
    out.isUnsafe = func.isUnsafe;
    out.isFailable = declaredFailable(func);
    out.isReactive = func.isReactive;
    for (size_t i = 0; i < func.params.size(); i++) {
        if (func.params[i].modifier == ParamModifier::EXCLUSIVE || func.params[i].returnsOwnership) out.exclusiveParams.add((int32_t)i);
        if (lentRef(func.params[i].type)) out.shownParams.add((int32_t)i);
    }
    std::vector<IrType> paramTypes;
    for (const IrParam& p : out.params) paramTypes.push_back(p.second);
    out.placeParams = placesAmong(paramTypes, out.exclusiveParams);
    out.variadicParam = variadicIndex(func.params, symbol->params);
    out.isPrecompiled = func.precompiled;
    out.isCopied = table.copiedFunctions.contains(func.name);
    return out;
}

/** Which of the [exclusive] parameters, of [types], are values the caller's own place holds rather than packs known by address. */
OrderedSet<int32_t> IrGenerator::placesAmong(const std::vector<IrType>& types, const OrderedSet<int32_t>& exclusive) {
    OrderedSet<int32_t> places;
    for (int32_t index : exclusive) {
        if (index >= (int32_t)types.size()) continue;
        const IrType& type = types[(size_t)index];
        const IrTypeNamed* named = irAs<IrTypeNamed>(type);
        bool choice = named && (table.lookupEnum(named->name) || table.lookupFail(named->name));
        bool byAddress = named && !choice && (table.lookupStruct(named->name) || table.lookupSpec(named->name));
        if (!byAddress && !irIs<IrTypeUnit>(type) && !irIs<IrTypeNothing>(type) && !irIs<IrTypeTask>(type)) places.add(index);
    }
    return places;
}

/** Where [params]' trailing `...name` sits among the lowered parameters. */
std::optional<int32_t> IrGenerator::variadicIndex(const std::vector<Param>& params, const std::vector<IrParam>& lowered) {
    if (params.empty() || !params.back().variadic) return std::nullopt;
    const std::string& name = params.back().name;
    for (size_t i = 0; i < lowered.size(); i++) {
        if (lowered[i].first == name) return (int32_t)i;
    }
    return std::nullopt;
}

/** True when [func] declares a `T ?! E` return type. */
bool IrGenerator::declaredFailable(const FuncDecl& func) { return is<TypeRefFailable>(func.returnType.ref); }

}  // namespace azora
