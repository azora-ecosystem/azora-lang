// The type function evaluator (see type_function_evaluator.h).
#include "semantic/type_function_evaluator.h"

#include "base/collections.h"
#include "base/failure.h"
#include "base/text.h"
#include "frontend/ast_util.h"
#include "frontend/token.h"
#include "semantic/constraints.h"

#include <algorithm>
#include <unordered_map>

namespace azora {
namespace TypeFunctionEvaluator {

namespace {

int rankNamed(const std::string& name) {
    static const std::unordered_map<std::string, int> ranks = {
        {"Bool", 0},  {"Byte", 1},   {"UByte", 2},  {"Short", 3}, {"UShort", 4},  {"Int", 5},    {"UInt", 6},
        {"Long", 7},  {"Size", 7},   {"ULong", 8},  {"USize", 8}, {"Cent", 9},    {"UCent", 10}, {"Half", 11},
        {"Float", 12}, {"Double", 13}, {"Quad", 14}, {"String", 15},
    };
    // `std__primitive__Half` is std's, in a program with a `Half` of its own.
    auto found = ranks.find(removePrefix(name, "std__primitive__"));
    return found == ranks.end() ? -1 : found->second;
}

int firstVariadicIndex(const TypeFunctionDecl& decl) {
    for (size_t i = 0; i < decl.params.size(); i++) {
        if (decl.params[i].variadic) return (int)i;
    }
    return -1;
}

template <class K, class H, class F>
K* edit(Arena& arena, const H& h, F&& f) {
    K c = cast<K>(h);
    f(c);
    return make(arena, std::move(c));
}

using Values = OrderedMap<std::string, TypeRef>;
using Packs = OrderedMap<std::string, std::vector<TypeRef>>;

struct Resolver {
    Arena& arena;
    OrderedMap<std::string, std::vector<const TypeFunctionDecl*>> declarations;
    std::vector<std::string> declarationNames;
    const Packs& substitutions;
    const std::unordered_set<std::string>& unresolvedParams;
    std::vector<std::string> stack;

    Resolver(Arena& arena, const std::vector<TypeFunctionDecl>& decls, const Packs& substitutions,
             const std::unordered_set<std::string>& unresolvedParams)
        : arena(arena), substitutions(substitutions), unresolvedParams(unresolvedParams) {
        for (const TypeFunctionDecl& d : decls) declarations.getOrPut(d.name, {}).push_back(&d);
        for (const auto& [name, _] : declarations) declarationNames.push_back(name);
    }

    TypeRef resolveAll(const TypeRef& t) { return resolve(t); }

    std::vector<TypeRef> resolveList(const std::vector<TypeRef>& types) {
        std::vector<TypeRef> out;
        out.reserve(types.size());
        for (const TypeRef& t : types) out.push_back(resolve(t));
        return out;
    }

    TypeRef resolve(const TypeRef& type) {
        switch (type.kind()) {
            case TypeRefKind::Named: {
                const TypeRefNamed& n = cast<TypeRefNamed>(type);
                if (TypeFunctionCall::isCall(n)) return resolveCall(n);
                if (n.args.empty()) {
                    if (const std::vector<TypeRef>* value = substitutions.get(n.name)) {
                        return value->size() == 1 ? (*value)[0] : type;
                    }
                }
                if (std::optional<std::string> name = typePropName(n)) {
                    return resolveCall(*TypeFunctionCall::create(arena, *name, n.args, n.valueArgs));
                }
                std::vector<TypeRef> args = resolveList(n.args);
                return edit<TypeRefNamed>(arena, type, [&](TypeRefNamed& c) { c.args = std::move(args); });
            }
            case TypeRefKind::Array: return edit<TypeRefArray>(arena, type, [&](TypeRefArray& c) { c.element = resolve(c.element); });
            case TypeRefKind::Map:
                return edit<TypeRefMap>(arena, type, [&](TypeRefMap& c) {
                    c.key = resolve(c.key);
                    c.value = resolve(c.value);
                });
            case TypeRefKind::Set: return edit<TypeRefSet>(arena, type, [&](TypeRefSet& c) { c.element = resolve(c.element); });
            case TypeRefKind::Function:
                return edit<TypeRefFunction>(arena, type, [&](TypeRefFunction& c) {
                    std::vector<TypeRef> params = resolveList(c.params);
                    TypeRef ret = resolve(c.ret);
                    std::vector<TypeRef> receivers = resolveList(c.receivers);
                    c.params = std::move(params);
                    c.ret = ret;
                    c.receivers = std::move(receivers);
                });
            case TypeRefKind::Tuple: return edit<TypeRefTuple>(arena, type, [&](TypeRefTuple& c) { c.elements = resolveList(c.elements); });
            case TypeRefKind::Nullable: return edit<TypeRefNullable>(arena, type, [&](TypeRefNullable& c) { c.inner = resolve(c.inner); });
            case TypeRefKind::Failable: {
                const TypeRefFailable& f = cast<TypeRefFailable>(type);
                // `T ?! E`: what is given for `E` is an error set, which is known by its name.
                std::vector<std::string> sets = f.errSets;
                for (std::string& set : sets) {
                    const std::vector<TypeRef>* given = substitutions.get(set);
                    const TypeRefNamed* named = given && given->size() == 1 ? as<TypeRefNamed>(given->front()) : nullptr;
                    if (named) set = named->name;
                }
                TypeRefFailable* resolved = makeFailable(arena, resolve(f.ok), sets);
                resolved->condition = f.condition;
                return resolved;
            }
            case TypeRefKind::Pointer: return edit<TypeRefPointer>(arena, type, [&](TypeRefPointer& c) { c.inner = resolve(c.inner); });
            case TypeRefKind::Reference: return edit<TypeRefReference>(arena, type, [&](TypeRefReference& c) { c.inner = resolve(c.inner); });
            default: return type;
        }
    }

    /** declarationNameFor, with the enclosing generic's parameters excluded. */
    std::optional<std::string> typePropName(const TypeRefNamed& type) {
        if (substitutions.contains(type.name) || unresolvedParams.count(type.name)) return std::nullopt;
        return declarationNameFor(type, declarationNames);
    }

    TypeRef resolveCall(const TypeRefNamed& call) {
        std::string name = TypeFunctionCall::name(call);
        std::vector<TypeRef> args;
        for (const TypeRef& argument : call.args) {
            const TypeRefNamed* n = as<TypeRefNamed>(argument);
            const std::vector<TypeRef>* spread = n && n->args.empty() ? substitutions.get(n->name) : nullptr;
            if (spread) {
                for (const TypeRef& t : *spread) args.push_back(resolve(t));
            } else {
                args.push_back(resolve(argument));
            }
        }
        for (const TypeRef& a : args) {
            if (containsUnresolvedParam(a)) return TypeFunctionCall::create(arena, name, args, call.valueArgs);
        }
        return evaluateCall(name, args, call.valueArgs);
    }

    bool containsUnresolvedParam(const TypeRef& type) {
        auto any = [&](const std::vector<TypeRef>& types) {
            return std::any_of(types.begin(), types.end(), [&](const TypeRef& t) { return containsUnresolvedParam(t); });
        };
        switch (type.kind()) {
            case TypeRefKind::Named: {
                const TypeRefNamed& n = cast<TypeRefNamed>(type);
                return unresolvedParams.count(n.name) != 0 || any(n.args);
            }
            case TypeRefKind::Array: return containsUnresolvedParam(cast<TypeRefArray>(type).element);
            case TypeRefKind::Map: return containsUnresolvedParam(cast<TypeRefMap>(type).key) || containsUnresolvedParam(cast<TypeRefMap>(type).value);
            case TypeRefKind::Set: return containsUnresolvedParam(cast<TypeRefSet>(type).element);
            case TypeRefKind::Function: {
                const TypeRefFunction& f = cast<TypeRefFunction>(type);
                return any(f.params) || any(f.receivers) || containsUnresolvedParam(f.ret);
            }
            case TypeRefKind::Tuple: return any(cast<TypeRefTuple>(type).elements);
            case TypeRefKind::Nullable: return containsUnresolvedParam(cast<TypeRefNullable>(type).inner);
            case TypeRefKind::Failable: return containsUnresolvedParam(cast<TypeRefFailable>(type).ok);
            case TypeRefKind::Pointer: return containsUnresolvedParam(cast<TypeRefPointer>(type).inner);
            case TypeRefKind::Reference: return containsUnresolvedParam(cast<TypeRefReference>(type).inner);
            default: return false;
        }
    }

    ConstraintEvaluator::Bindings constraintBindings(const TypeFunctionDecl& declaration, const std::vector<TypeRef>& args) {
        std::vector<std::string> names;
        for (const TypeFunctionParam& p : declaration.params) names.push_back(p.name);
        return ConstraintEvaluator::bindingsFor(arena, names, variadicParamOf(declaration), args);
    }

    /** A constraint mismatch means "not this overload"; Unknown is applicable. */
    bool isCandidateApplicable(const TypeFunctionDecl& candidate, const std::vector<TypeRef>& args) {
        return ConstraintEvaluator::evaluate(arena, candidate.whereClause, constraintBindings(candidate, args), nullptr).kind !=
               ConstraintEvaluator::Outcome::Kind::Violated;
    }

    void validateSpecialization(const std::string& name, const TypeFunctionDecl& declaration, const std::vector<TypeRef>& args) {
        ConstraintEvaluator::Outcome outcome =
            ConstraintEvaluator::evaluate(arena, declaration.whereClause, constraintBindings(declaration, args), nullptr);
        if (outcome.kind == ConstraintEvaluator::Outcome::Kind::Violated) {
            fail("Type property '" + name + "' does not satisfy its 'where' clause: " + outcome.text);
        }
    }

    TypeRef evaluateCall(const std::string& name, const std::vector<TypeRef>& args, const std::vector<Expr>& valueArgs = {}) {
        static const std::vector<const TypeFunctionDecl*> none;
        const std::vector<const TypeFunctionDecl*>* found = declarations.get(name);
        const std::vector<const TypeFunctionDecl*>& overloads = found ? *found : none;
        const TypeFunctionDecl* fixed = nullptr;
        for (const TypeFunctionDecl* d : overloads) {
            if (!variadicParamOf(*d) && d->params.size() == args.size()) {
                fixed = d;
                break;
            }
        }
        std::vector<const TypeFunctionDecl*> variadics;
        for (const TypeFunctionDecl* d : overloads) {
            if (variadicParamOf(*d)) variadics.push_back(d);
        }
        std::stable_sort(variadics.begin(), variadics.end(), [](const TypeFunctionDecl* a, const TypeFunctionDecl* b) {
            return firstVariadicIndex(*a) > firstVariadicIndex(*b);
        });
        const TypeFunctionDecl* matchingVariadic = nullptr;
        for (const TypeFunctionDecl* candidate : variadics) {
            int fixedCount = firstVariadicIndex(*candidate);
            if ((int64_t)args.size() >= fixedCount && isCandidateApplicable(*candidate, args)) {
                matchingVariadic = candidate;
                break;
            }
        }
        const TypeFunctionDecl* declaration = fixed ? fixed : matchingVariadic ? matchingVariadic : (variadics.empty() ? nullptr : variadics[0]);
        if (!declaration) {
            if (overloads.empty()) fail("Unknown type property '" + name + "'");
            std::vector<size_t> sizes;
            for (const TypeFunctionDecl* d : overloads) {
                if (!variadicParamOf(*d) && std::find(sizes.begin(), sizes.end(), d->params.size()) == sizes.end()) sizes.push_back(d->params.size());
            }
            std::sort(sizes.begin(), sizes.end());
            std::vector<std::string> shown;
            for (size_t s : sizes) shown.push_back(str((long long)s));
            fail("Type property '" + name + "' has no overload for " + str((long long)args.size()) + " argument(s); expected " +
                 join(shown, " or "));
        }
        if (contains(stack, declaration->name)) {
            std::vector<std::string> chain = stack;
            chain.push_back(declaration->name);
            fail("Recursive type-property call detected: " + join(chain, " -> "));
        }
        int variadicIndex = firstVariadicIndex(*declaration);
        size_t fixedCount = variadicIndex < 0 ? declaration->params.size() : (size_t)variadicIndex;
        if (args.size() < fixedCount) {
            fail("Type property '" + name + "' expects at least " + str((long long)fixedCount) + " argument(s), got " +
                 str((long long)args.size()));
        }
        validateSpecialization(name, *declaration, args);

        Values values;
        Packs packs;
        for (size_t index = 0; index < declaration->params.size(); index++) {
            const TypeFunctionParam& param = declaration->params[index];
            if (param.variadic) {
                packs.set(param.name, std::vector<TypeRef>(args.begin() + (std::ptrdiff_t)std::min(index, args.size()), args.end()));
            } else {
                values.set(param.name, at(args, (int64_t)index));
            }
        }
        // Value parameters bind positionally, as the literal they were called with.
        for (size_t index = 0; index < declaration->valueParams.size(); index++) {
            const Param& param = declaration->valueParams[index];
            if (index >= valueArgs.size()) continue;
            const Expr& literal = valueArgs[index];
            std::optional<std::string> bound;
            if (const ExprBoolLiteral* b = as<ExprBoolLiteral>(literal)) bound = str(b->value);
            else if (const ExprIntLiteral* i = as<ExprIntLiteral>(literal)) bound = str((long long)i->value);
            else if (const ExprStringLiteral* s = as<ExprStringLiteral>(literal)) bound = s->value;
            if (bound) {
                TypeRefNamed named;
                named.name = *bound;
                values.set(param.name, make(arena, std::move(named)));
            }
        }
        stack.push_back(declaration->name);
        Finally pop{[&] { stack.pop_back(); }};
        TypeRef result = execute(declaration->body, values, packs);
        if (!result) fail("Type property '" + name + "' completed without returning a type");
        return result;
    }

    TypeRef execute(const std::vector<TypeFunctionStmt>& statements, Values& values, const Packs& packs) {
        for (const TypeFunctionStmt& statement : statements) {
            switch (statement.kind()) {
                case TypeFunctionStmtKind::Binding: {
                    const TypeFunctionStmtBinding& s = cast<TypeFunctionStmtBinding>(statement);
                    TypeRef value = evaluate(s.value, values, packs);
                    values.set(s.name, value);
                    break;
                }
                case TypeFunctionStmtKind::Assignment: {
                    const TypeFunctionStmtAssignment& s = cast<TypeFunctionStmtAssignment>(statement);
                    if (!values.contains(s.name)) fail("Unknown type binding '" + s.name + "'");
                    TypeRef value = evaluate(s.value, values, packs);
                    values.set(s.name, value);
                    break;
                }
                case TypeFunctionStmtKind::ForEach: {
                    const TypeFunctionStmtForEach& s = cast<TypeFunctionStmtForEach>(statement);
                    const std::vector<TypeRef>* elements = packs.get(s.packName);
                    if (!elements) fail("'" + s.packName + "' is not a variadic type parameter");
                    if (s.startIndex < 0 || (size_t)s.startIndex > elements->size()) {
                        fail("Type-pack slice starts at " + str(s.startIndex) + ", but '" + s.packName + "' has " +
                             str((long long)elements->size()) + " element(s)");
                    }
                    for (size_t i = (size_t)s.startIndex; i < elements->size(); i++) {
                        values.set(s.name, (*elements)[i]);
                        if (TypeRef result = execute(s.body, values, packs)) return result;
                    }
                    values.remove(s.name);
                    break;
                }
                case TypeFunctionStmtKind::If: {
                    const TypeFunctionStmtIf& s = cast<TypeFunctionStmtIf>(statement);
                    const std::vector<TypeFunctionStmt>& branch = evaluateCondition(s.condition, values, packs) ? s.thenBody : s.elseBody;
                    if (TypeRef result = execute(branch, values, packs)) return result;
                    break;
                }
                case TypeFunctionStmtKind::Return: return evaluate(cast<TypeFunctionStmtReturn>(statement).value, values, packs);
                default: AZORA_UNREACHABLE();
            }
        }
        return TypeRef{};
    }

    TypeRef evaluate(const TypeFunctionExpr& expression, const Values& values, const Packs& packs) {
        switch (expression.kind()) {
            case TypeFunctionExprKind::Reference: {
                const std::string& name = cast<TypeFunctionExprReference>(expression).name;
                if (const TypeRef* value = values.get(name)) return *value;
                if (const std::vector<TypeRef>* pack = packs.get(name)) {
                    if (pack->size() == 1) return (*pack)[0];
                }
                TypeRefNamed named;
                named.name = name;
                return make(arena, std::move(named));
            }
            case TypeFunctionExprKind::Nullable:
                return make(arena, TypeRefNullable{evaluate(cast<TypeFunctionExprNullable>(expression).inner, values, packs)});
            case TypeFunctionExprKind::PackElement: {
                const TypeFunctionExprPackElement& e = cast<TypeFunctionExprPackElement>(expression);
                const std::vector<TypeRef>* pack = packs.get(e.packName);
                if (!pack || e.index < 0 || (size_t)e.index >= pack->size()) {
                    fail("Type pack '" + e.packName + "' has no element " + str(e.index));
                }
                return (*pack)[(size_t)e.index];
            }
            case TypeFunctionExprKind::Call: {
                const TypeFunctionExprCall& c = cast<TypeFunctionExprCall>(expression);
                std::vector<TypeRef> args;
                for (const TypeFunctionExpr& argument : c.args) {
                    const TypeFunctionExprReference* ref = as<TypeFunctionExprReference>(argument);
                    const std::vector<TypeRef>* pack = ref ? packs.get(ref->name) : nullptr;
                    if (pack) {
                        args.insert(args.end(), pack->begin(), pack->end());
                    } else {
                        args.push_back(evaluate(argument, values, packs));
                    }
                }
                return evaluateCall(c.name, args);
            }
            case TypeFunctionExprKind::Conditional: {
                const TypeFunctionExprConditional& c = cast<TypeFunctionExprConditional>(expression);
                return evaluateCondition(c.condition, values, packs) ? evaluate(c.thenValue, values, packs)
                                                                     : evaluate(c.elseValue, values, packs);
            }
            default: AZORA_UNREACHABLE();
        }
    }

    bool evaluateCondition(const TypeFunctionCondition& condition, const Values& values, const Packs& packs) {
        // A conjunction of `Bool` parameters, each bound as the literal it was called with.
        if (!condition.valueFlags.empty()) {
            for (size_t index = 0; index < condition.valueFlags.size(); index++) {
                const TypeRef* value = values.get(condition.valueFlags[index]);
                const TypeRefNamed* bound = value ? as<TypeRefNamed>(*value) : nullptr;
                if (!bound || bound->name != str((bool)condition.flagsExpected[index])) return false;
            }
            return true;
        }
        TypeRef left = evaluate(condition.left, values, packs);
        TypeRef right = evaluate(condition.right, values, packs);
        if (!condition.compareRank) {
            switch (condition.operator_) {
                case TokenType::EQUAL_EQUAL: return sameTypeRef(left, right);
                case TokenType::BANG_EQUAL: return !sameTypeRef(left, right);
                default: fail("Type values support only == and != unless both operands use '.rank'");
            }
        }
        int leftRank = rankOf(left);
        int rightRank = rankOf(right);
        switch (condition.operator_) {
            case TokenType::GREATER: return leftRank > rightRank;
            case TokenType::GREATER_EQUAL: return leftRank >= rightRank;
            case TokenType::LESS: return leftRank < rightRank;
            case TokenType::LESS_EQUAL: return leftRank <= rightRank;
            case TokenType::EQUAL_EQUAL: return leftRank == rightRank;
            case TokenType::BANG_EQUAL: return leftRank != rightRank;
            default: fail(std::string("Unsupported ranked type comparison '") + tokenTypeName(condition.operator_) + "'");
        }
    }

    int rankOf(const TypeRef& type) {
        const TypeRefNamed* n = as<TypeRefNamed>(type);
        if (!n || !n->args.empty()) fail("Type '" + toString(type) + "' does not have a numeric promotion rank");
        int rank = rankNamed(n->name);
        if (rank < 0) fail("Type '" + n->name + "' does not have a numeric promotion rank");
        return rank;
    }
};

}  // namespace

TypeRef resolve(Arena& arena, const TypeRef& type, const std::vector<TypeFunctionDecl>& declarations,
                const OrderedMap<std::string, std::vector<TypeRef>>& substitutions, const std::unordered_set<std::string>& unresolvedParams) {
    Resolver resolver(arena, declarations, substitutions, unresolvedParams);
    return resolver.resolve(type);
}

std::optional<std::string> declarationNameFor(const TypeRefNamed& type, const std::vector<std::string>& declaredNames) {
    std::vector<std::string> candidates;
    if (type.qualifier) candidates.push_back(replaceAll(*type.qualifier, "::", "__") + "__" + type.name);
    candidates.push_back(type.name);
    for (const std::string& c : candidates) {
        if (contains(declaredNames, c)) return c;
    }
    // A bare use inside the declaring scope: exactly one mangled declaration ending in this name.
    std::vector<std::string> matches;
    std::string suffix = "__" + type.name;
    for (const std::string& name : declaredNames) {
        if (endsWith(name, suffix) && !contains(matches, name)) matches.push_back(name);
    }
    if (matches.size() == 1) return matches[0];
    return std::nullopt;
}

}  // namespace TypeFunctionEvaluator
}  // namespace azora
