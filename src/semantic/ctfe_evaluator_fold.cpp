// CtfeEvaluator, second half: expression folding, the
// constant helpers, `reflect` scope queries, and the interpreter that runs a
// function body on constant arguments.
#include "semantic/ctfe_evaluator.h"

#include "base/collections.h"
#include "base/failure.h"
#include "base/int_math.h"
#include "base/numbers.h"
#include "base/stack_guard.h"
#include "base/text.h"
#include "frontend/ast_rewriter.h"
#include "frontend/ast_util.h"
#include "frontend/local_names.h"
#include "ir/ir_type.h"
#include "semantic/decorator_metadata.h"
#include "semantic/type_resolver.h"
#include "stdlib/az_stdlib.h"

#include <algorithm>
#include <functional>

namespace azora {

namespace {

template <class K, class H, class F>
K* edit(Arena& arena, const H& h, F&& f) {
    K c = cast<K>(h);
    f(c);
    return make(arena, std::move(c));
}

const std::unordered_set<std::string>& numericTypes() {
    static const std::unordered_set<std::string> names = {
        "Byte", "Short", "Int", "Long", "Cent", "UByte", "UShort", "UInt", "ULong", "UCent", "Half", "Float", "Double", "Quad",
    };
    return names;
}

/** Intrinsics.RUNTIME: runtime functions the backends supply despite their ordinary std bodies. */
bool isRuntimeIntrinsic(const std::string& name) { return name == "toString" || name == "concurrency_cancel"; }

/** The implicit top-level scope reported for globally declared names. */
const ScopeMeta& globalScope() {
    static const ScopeMeta scope{std::string("global"), false, nullptr};
    return scope;
}

ExprIntLiteral* intLiteral(Arena& arena, int64_t value, int32_t line) { return make(arena, ExprIntLiteral{value, line}); }
ExprBoolLiteral* boolLiteral(Arena& arena, bool value, int32_t line) { return make(arena, ExprBoolLiteral{value, line}); }
ExprDoubleLiteral* doubleLiteral(Arena& arena, double value, int32_t line) { return make(arena, ExprDoubleLiteral{value, line}); }
ExprStringLiteral* stringLiteral(Arena& arena, std::string value, int32_t line) {
    return make(arena, ExprStringLiteral{std::move(value), line});
}

/** [s] repeated [n] times. */
std::string repeated(const std::string& text, int32_t count) {
    if (count < 0) failArgument("Count 'n' must be non-negative, but was " + str(count) + ".");
    return repeat(text, count);
}

}  // namespace

// -- Reflection bookkeeping and conformance -------------------------------------

void CtfeEvaluator::recordReflectionType(const std::string& name, const TypeAnnotation& annotation, const Expr& initializer) {
    const TypeRef& explicitRef = annotation.ref;
    std::optional<std::string> type;
    if (const TypeRefReference* reference = as<TypeRefReference>(explicitRef)) {
        type = displayName(reference->inner);
    } else if (!explicitRef) {
        if (const ExprCall* call = as<ExprCall>(initializer)) type = call->callee;
    } else {
        type = displayName(explicitRef);
    }
    if (type) reflectionTypes[name] = *type;
}

std::optional<bool> CtfeEvaluator::conformanceOf(const std::string& typeName, const std::string& specName, const Program& program) {
    // Named integer widths are aliases of Int<N>/UInt<N>: consult the family's conformances.
    std::optional<IrType> primitive;
    if (IrTypes::isPrimitiveName(typeName)) {
        try {
            primitive = IrTypes::fromName(typeName);
        } catch (const CompileFailure&) {
            primitive = std::nullopt;
        }
    }
    const IrTypeInteger* integer = primitive ? irAs<IrTypeInteger>(*primitive) : nullptr;
    if (integer && table.lookupSpec(specName)) {
        return table.conformsTo(typeName, specName) || table.conformsTo(integer->isSigned ? "Int" : "UInt", specName);
    }
    bool declared = false;
    for (const TopLevel& item : program.items) {
        const TopLevelPack* pack = as<TopLevelPack>(item);
        const TopLevelEnum* e = as<TopLevelEnum>(item);
        const TopLevelSpec* spec = as<TopLevelSpec>(item);
        if ((pack && pack->name == typeName) || (e && e->name == typeName) || (spec && spec->name == typeName)) {
            declared = true;
            break;
        }
    }
    if (!declared) return std::nullopt;
    std::unordered_set<std::string> seen;
    // A spec may itself refine another, so the question is reachability.
    std::function<bool(const std::string&)> conforms = [&](const std::string& from) -> bool {
        if (!seen.insert(from).second) return false;
        std::vector<std::string> specs;
        for (const TopLevel& item : program.items) {
            const TopLevelImpl* impl = as<TopLevelImpl>(item);
            if (impl && impl->typeName == from && impl->traitName) specs.push_back(*impl->traitName);
        }
        for (const std::string& s : specs) {
            if (s == specName || conforms(s)) return true;
        }
        return false;
    };
    return conforms(typeName);
}

std::pair<std::vector<Expr>, bool> CtfeEvaluator::spliceInlineForArgs(const std::vector<Expr>& args, const Program& program) {
    if (std::none_of(args.begin(), args.end(), [](const Expr& a) { return is<ExprInlineForArgs>(a); })) return {args, false};
    bool changed = false;
    std::vector<Expr> result;
    for (const Expr& arg : args) {
        const ExprInlineForArgs* loop = as<ExprInlineForArgs>(arg);
        std::optional<std::vector<int64_t>> values;
        if (loop) values = constantRangeOf(loop->iterable, program);
        if (!loop || !values) {
            result.push_back(arg);
            continue;
        }
        changed = true;
        for (size_t index = 0; index < values->size(); index++) {
            Env bound;
            bound.set(loop->name, make(arena, ExprIntLiteral{(*values)[index], loop->line, loop->column}));
            if (loop->indexName) bound.set(*loop->indexName, make(arena, ExprIntLiteral{(int64_t)index, loop->line, loop->column}));
            // The body may be a loop itself, whose range may name this one's variable.
            for (const Expr& each : spliceInlineForArgs({substituteInExpr(loop->body, bound)}, program).first) result.push_back(each);
        }
    }
    return {result, changed};
}

std::pair<std::vector<Expr>, bool> CtfeEvaluator::foldArguments(const std::vector<Expr>& args, const Program& program) {
    auto [spliced, changed] = spliceInlineForArgs(args, program);
    std::vector<Expr> folded;
    folded.reserve(spliced.size());
    for (const Expr& arg : spliced) {
        Exprs result = foldExpr(arg, program);
        changed = changed || result.second;
        folded.push_back(result.first);
    }
    return {std::move(folded), changed};
}

/** What an integer type's name is here when the type is one no width is known of: a type parameter. */
static const std::string kUnknownInteger = "?";

std::optional<std::vector<int64_t>> CtfeEvaluator::constantRangeOf(const Expr& iterable, const Program& program) {
    const ExprRange* range = as<ExprRange>(iterable);
    if (!range) return std::nullopt;
    Expr from = foldExpr(range->from, program).first;
    const ExprIntLiteral* fromValue = as<ExprIntLiteral>(from);
    if (!fromValue) return std::nullopt;
    Expr to = foldExpr(range->to, program).first;
    const ExprIntLiteral* toValue = as<ExprIntLiteral>(to);
    if (!toValue) return std::nullopt;
    return constantProgression(*range, fromValue->value, toValue->value);
}

/**
 * What [body] returns, where all it does is choose: `if a { return x } return y` is `if a then x else y`. None where it does
 * anything else. An `inline if` chooses here and now: [decided] says how, or that it cannot yet.
 */
Expr CtfeEvaluator::returnedValue(const std::vector<Stmt>& body, const std::function<std::optional<bool>(const Expr&)>& decided,
                                  size_t from) {
    if (from >= body.size()) return Expr{};
    bool last = from + 1 == body.size();
    if (const StmtReturn* returned = as<StmtReturn>(body[from])) return last ? returned->value : Expr{};
    if (const StmtInlineIf* constant = as<StmtInlineIf>(body[from])) {
        std::optional<bool> holds = decided(constant->condition);
        if (!holds) return Expr{};
        const std::vector<Stmt>* taken = *holds ? &constant->thenBranch : constant->elseBranch ? &*constant->elseBranch : nullptr;
        if (!taken || taken->empty()) return returnedValue(body, decided, from + 1);
        return returnedValue(*taken, decided);
    }
    const StmtIf* choice = as<StmtIf>(body[from]);
    if (!choice || (choice->elseBranch && !last)) return Expr{};
    Expr chosen = returnedValue(choice->thenBranch, decided);
    Expr other = !chosen ? Expr{} : choice->elseBranch ? returnedValue(*choice->elseBranch, decided) : returnedValue(body, decided, from + 1);
    return other ? Expr(make(arena, ExprIfExpr{choice->condition, chosen, other, choice->line, choice->column, choice->length})) : Expr{};
}

Expr CtfeEvaluator::inlineCallAsExpression(const ExprCall& call, const std::vector<Expr>& args, const Program& program) {
    const FuncDecl* decl = functionNamed(program, call.callee, true);
    if (!decl) return Expr{};
    for (const Param& p : decl->params) {
        if (p.variadic) return Expr{};
    }
    Env constants = constTypeArguments(*decl, call.typeArgs);
    Expr value = returnedValue(decl->body, [&](const Expr& condition) -> std::optional<bool> {
        Expr stated = substituteInExpr(foldTypeNames(condition, *decl, call, program), constants);
        Exprs folded = foldCompileTimeExpr(stated, program);
        const ExprBoolLiteral* holds = as<ExprBoolLiteral>(folded.first);
        return holds ? std::optional<bool>(holds->value) : std::nullopt;
    });
    // One that returns nothing, and whose body is a call of another.
    const StmtExprStmt* only = !value && decl->body.size() == 1 && !decl->returnType.isExplicit() ? as<StmtExprStmt>(decl->body[0]) : nullptr;
    if (only) value = only->expr;
    // What cannot stand in place of the call stays a function that is called.
    if (!value || !fitsInPlace(*decl, {make(arena, StmtExprStmt{value, call.line, call.column})}, args, program)) {
        return callOfCopy(*decl, call, args, program);
    }
    Expr returned = foldTypeNames(value, *decl, call, program);
    Env bindings = constants;
    for (size_t index = 0; index < decl->params.size(); index++) {
        const Param& param = decl->params[index];
        Expr argument = index < args.size() ? args[index] : param.defaultValue;
        if (!argument) return Expr{};
        bindings.set(param.name, spelledOut(asDeclaredValue(argument, param.type), typeStatedBy(param.type, *decl, call.typeArgs), program));
    }
    return foldExpr(substituteInExpr(returned, bindings), program).first;
}

/** [declared] as a call with [typeArgs] states it: `T` is the type the call gives `T`. */
TypeRef CtfeEvaluator::typeStatedBy(const TypeRef& declared, const FuncDecl& decl, const std::vector<TypeRef>& typeArgs) {
    TypeRef type = declared;
    while (const TypeRefReference* r = as<TypeRefReference>(type)) type = r->inner;
    const TypeRefNamed* parameter = as<TypeRefNamed>(type);
    for (size_t i = 0; parameter && parameter->args.empty() && i < decl.typeParams.size() && i < typeArgs.size(); i++) {
        if (decl.typeParams[i] == parameter->name) return typeArgs[i];
    }
    return type;
}

/**
 * [argument] with the type its place gave it written in, for the body it is put in may not say it:
 * `.(1, 2)` given to a `T` that is a `Position` is `Position(1, 2)`.
 */
Expr CtfeEvaluator::spelledOut(const Expr& argument, const TypeRef& type, const Program& program) {
    const ExprInferredMember* inferred = as<ExprInferredMember>(argument);
    const TypeRefNamed* named = inferred ? as<TypeRefNamed>(type) : nullptr;
    if (!named || inferred->scopeCall || inferred->scopeRead) return argument;
    bool declared = std::any_of(program.items.begin(), program.items.end(), [&](const TopLevel& item) {
        const TopLevelPack* pack = as<TopLevelPack>(item);
        const TopLevelEnum* choice = as<TopLevelEnum>(item);
        const TopLevelSlot* slot = as<TopLevelSlot>(item);
        return (pack && pack->name == named->name) || (choice && choice->name == named->name) || (slot && slot->name == named->name);
    });
    if (!declared) return argument;
    if (inferred->name.empty()) {
        ExprCall built;
        built.callee = named->name;
        built.args = inferred->ctorArgs.value_or(std::vector<Expr>{});
        built.typeArgs = named->args;
        built.line = inferred->line;
        built.column = inferred->column;
        built.length = inferred->length;
        return make(arena, std::move(built));
    }
    Expr owner = make(arena, ExprIdentifier{named->name, inferred->line, inferred->column, u16len(named->name)});
    if (!inferred->ctorArgs) return make(arena, ExprMember{owner, inferred->name, inferred->line, inferred->column, inferred->length});
    return make(arena, ExprMethodCall{owner, inferred->name, *inferred->ctorArgs, inferred->line, inferred->column, inferred->length, {}});
}

/** The body of an `inline func<T>`, written for one call: `T` is the type the call gives it, and what `T` is asked is answered. */
struct BoundBody {
    CtfeEvaluator& evaluator;
    Arena& arena;
    const Program& program;
    const ExprCall& call;
    OrderedMap<std::string, TypeRef> bound;
    /** `T.typeName` names the *type*, not how it is borrowed. */
    OrderedMap<std::string, std::string> names;
    AstRewriter r;

    BoundBody(CtfeEvaluator& evaluator, const FuncDecl& decl, const ExprCall& call, const Program& program)
        : evaluator(evaluator), arena(evaluator.arena), program(program), call(call), r(evaluator.arena) {
        for (size_t i = 0; i < decl.typeParams.size() && i < call.typeArgs.size(); i++) {
            bound.set(decl.typeParams[i], call.typeArgs[i]);
            names.set(decl.typeParams[i], displayName(bare(call.typeArgs[i])));
        }
        r.onTypeRef = [this](AstRewriter& self, const TypeRef& ref) -> TypeRef {
            const TypeRefNamed* n = as<TypeRefNamed>(ref);
            const TypeRef* given = n && n->args.empty() ? bound.get(n->name) : nullptr;
            return given ? *given : self.baseTypeRef(ref);
        };
        r.onExpr = [this](AstRewriter& self, const Expr& e) { return expr(self, e); };
    }

    static TypeRef bare(TypeRef ref) {
        while (const TypeRefReference* r = as<TypeRefReference>(ref)) ref = r->inner;
        return ref;
    }

    /** Whether what [aboutParameter] last found is asked of a parameter that [isOpen]. */
    bool openQuery = false;

    Expr renamed(const ExprIdentifier& id, const std::string& name) { return make(arena, ExprIdentifier{name, id.line, id.column, u16len(name)}); }

    /** The type [e] names where it is a bound parameter, or null. */
    const std::string* parameter(const Expr& e) const {
        const ExprIdentifier* id = as<ExprIdentifier>(e);
        return id ? names.get(id->name) : nullptr;
    }

    /** Whether [param] is bound to a parameter of the inline function this body is put in, which each call of it settles. */
    bool isOpen(const std::string& param) const {
        TypeRef type = bare(*bound.get(param));
        const TypeRefNamed* n = as<TypeRefNamed>(type);
        return n && n->args.empty() && evaluator.openTypeParams.count(n->name);
    }

    /** Bound to a parameter of the erased generic being folded, `T.typeName` has no name to fold to. */
    void requireName(const std::string& param) {
        TypeRef type = bare(*bound.get(param));
        const TypeRefNamed* erased = as<TypeRefNamed>(type);
        if (!erased || !erased->args.empty() || !evaluator.erasedTypeParams.count(erased->name) || !evaluator.activeErrors) return;
        std::string refusal = "line " + str(call.line) + ": '" + call.callee + "<" + erased->name + ">' needs the name of '" + erased->name +
                              "', but generics are erased, so inside a generic function '" + erased->name +
                              "' has none at run time - take what is looked up by name (such as the Storage<" + erased->name +
                              ">) as a parameter from a caller that names the type";
        if (!contains(*evaluator.activeErrors, refusal)) evaluator.activeErrors->push_back(std::move(refusal));
    }

    /** The query [e] makes of a bound parameter's declaration, asked of the type it is bound to; null for anything else. */
    ExprCall* aboutParameter(const Expr& e, const char* query) {
        const ExprCall* asked = as<ExprCall>(e);
        if (!asked || asked->callee != query || asked->args.size() != 1) return nullptr;
        const std::string* name = parameter(asked->args[0]);
        if (!name) return nullptr;
        openQuery = isOpen(cast<ExprIdentifier>(asked->args[0]).name);
        Expr type = renamed(cast<ExprIdentifier>(asked->args[0]), *name);
        return edit<ExprCall>(arena, e, [&](ExprCall& c) { c.args = {type}; });
    }

    Expr expr(AstRewriter& self, const Expr& e) {
        if (const ExprMember* m = as<ExprMember>(e)) {
            if (m->name == "typeName") {
                if (const std::string* name = parameter(m->target)) {
                    const ExprIdentifier& asked = cast<ExprIdentifier>(m->target);
                    if (isOpen(asked.name)) return edit<ExprMember>(arena, e, [&](ExprMember& c) { c.target = renamed(asked, *name); });
                    if (!AzStdlib::checkBridgeProperty("std.core.Type", m->name, m->line, "String", evaluator.activeErrors)) return e;
                    requireName(asked.name);
                    return make(arena, ExprStringLiteral{*name, m->line, m->column});
                }
            }
            // `reflect<T>.annotMeta<D>.field` - what the type the parameter is bound to was decorated with.
            if (ExprCall* query = aboutParameter(m->target, "__annotMeta")) {
                if (openQuery) return edit<ExprMember>(arena, e, [&](ExprMember& c) { c.target = Expr(query); });
                return evaluator.decoratorValue(*m, *query, program);
            }
        }
        if (ExprCall* query = aboutParameter(e, "__hasAnnot")) {
            return openQuery ? Expr(query) : evaluator.decoratorAnswer(*query, program);
        }
        Expr rewritten = self.baseExpr(e);
        // Each place the body is put in has blocks and `.(…)` of its own.
        if (is<ExprLambda>(rewritten)) return edit<ExprLambda>(arena, rewritten, [](ExprLambda& c) { c.site = ExprLambda::nextSite(); });
        return rewritten;
    }
};

Expr CtfeEvaluator::foldTypeNames(const Expr& expr, const FuncDecl& decl, const ExprCall& call, const Program& program) {
    if (decl.typeParams.empty() || call.typeArgs.empty()) return expr;
    return BoundBody(*this, decl, call, program).r.expr(expr);
}

std::vector<Stmt> CtfeEvaluator::foldTypeNames(const std::vector<Stmt>& body, const FuncDecl& decl, const ExprCall& call, const Program& program) {
    if (decl.typeParams.empty() || call.typeArgs.empty()) return body;
    return BoundBody(*this, decl, call, program).r.stmts(body);
}

std::optional<std::string> CtfeEvaluator::spliceName(const std::string& name, const Env& values) {
    if (!contains(name, '$')) return std::nullopt;
    std::string result = name;
    bool replaced = false;
    // Longest name first, so `$row` is not read as `$r` followed by `ow`.
    std::vector<std::string> keys;
    for (const auto& [key, _] : values) keys.push_back(key);
    std::stable_sort(keys.begin(), keys.end(), [](const std::string& a, const std::string& b) { return u16len(a) > u16len(b); });
    for (const std::string& binding : keys) {
        std::string marker = "$" + binding;
        if (!contains(result, marker)) continue;
        std::optional<std::string> text = constantText(*values.get(binding));
        if (!text) continue;
        result = replaceAll(result, marker, *text);
        replaced = true;
    }
    if (!replaced) return std::nullopt;
    return result;
}

std::string CtfeEvaluator::exprText(const Expr& expr) { return structuralKey(expr); }

// -- Expression folding ---------------------------------------------------------

CtfeEvaluator::Exprs CtfeEvaluator::foldExpr(const Expr& expr, const Program& program) {
    Exprs result = foldExprInner(expr, program);
    // Each pass rebuilds the nodes it walks; one an earlier pass folded a call
    // into still stands for that call.
    if (const ExprCall* written = table.semanticFacts.foldedCall(expr); written && !table.semanticFacts.foldedCall(result.first)) {
        table.semanticFacts.folded(result.first, *written);
    }
    return result;
}

CtfeEvaluator::Exprs CtfeEvaluator::foldExprInner(const Expr& expr, const Program& program) {
    auto unchanged = Exprs{expr, false};
    switch (expr.kind()) {
        // `.(args)` carries ordinary expressions; they fold as any call's arguments do.
        case ExprKind::InferredMember: {
            const ExprInferredMember& m = cast<ExprInferredMember>(expr);
            if (!m.ctorArgs) return unchanged;
            auto [folded, changed] = foldArguments(*m.ctorArgs, program);
            if (!changed) return unchanged;
            return {edit<ExprInferredMember>(arena, expr, [&, args = std::move(folded)](auto& c) { c.ctorArgs = args; }), true};
        }
        case ExprKind::MapEntryArg:
        case ExprKind::InlineForArgs: return unchanged;
        case ExprKind::InCheck: {
            const ExprInCheck& c = cast<ExprInCheck>(expr);
            Exprs value = foldExpr(c.value, program);
            Exprs collection = foldExpr(c.collection, program);
            return {edit<ExprInCheck>(arena, expr, [&](auto& n) {
                        n.value = value.first;
                        n.collection = collection.first;
                    }),
                    value.second || collection.second};
        }
        case ExprKind::Binary: {
            const ExprBinary& b = cast<ExprBinary>(expr);
            Exprs left = foldExpr(b.left, program);
            Exprs right = foldExpr(b.right, program);
            // Runtime arithmetic needs its resolved width: do not fold it untyped.
            bool arithmetic = b.op == TokenType::PLUS || b.op == TokenType::MINUS || b.op == TokenType::STAR ||
                              b.op == TokenType::SLASH || b.op == TokenType::PERCENT;
            bool untypedRuntimeArithmetic =
                compileTimeDepth == 0 && is<ExprIntLiteral>(left.first) && is<ExprIntLiteral>(right.first) && arithmetic;
            Expr folded = untypedRuntimeArithmetic ? Expr{} : tryFoldBinary(left.first, b.op, right.first, b.line);
            if (!folded && compileTimeDepth > 0) folded = tryFoldCases(left.first, b.op, right.first, b.line);
            if (!folded && compileTimeDepth > 0) {
                // Literals alone take the type the constant states.
                TypeRef type = constantType(b.left, program);
                if (!type && statedFor == nodeId(expr)) type = statedType;
                folded = tryFoldBits(left.first, b.op, right.first, type ? integerNameOf(type) : std::string(), b.line);
            }
            if (folded) return {folded, true};
            return {edit<ExprBinary>(arena, expr, [&](auto& n) {
                        n.left = left.first;
                        n.right = right.first;
                    }),
                    left.second || right.second};
        }
        case ExprKind::Unary: {
            const ExprUnary& u = cast<ExprUnary>(expr);
            Exprs operand = foldExpr(u.operand, program);
            Expr folded = tryFoldUnary(u.op, operand.first, u.line);
            if (folded) return {folded, true};
            return {edit<ExprUnary>(arena, expr, [&](auto& n) { n.operand = operand.first; }), operand.second};
        }
        case ExprKind::IncDec: return unchanged;
        case ExprKind::SetLiteral: {
            auto [elements, changed] = foldArguments(cast<ExprSetLiteral>(expr).elements, program);
            return {edit<ExprSetLiteral>(arena, expr, [&, folded = std::move(elements)](auto& n) { n.elements = folded; }), changed};
        }
        case ExprKind::Call: return foldCall(cast<ExprCall>(expr), expr, program);
        case ExprKind::Grouping: {
            Exprs inner = foldExpr(cast<ExprGrouping>(expr).expr, program);
            if (isConstant(inner.first)) return {inner.first, true};
            return {edit<ExprGrouping>(arena, expr, [&](auto& n) { n.expr = inner.first; }), inner.second};
        }
        // Substitute inline fin bindings
        case ExprKind::Identifier: {
            const ExprIdentifier& id = cast<ExprIdentifier>(expr);
            const Expr* inlineValue = inlineEnv.get(id.name);
            if (inlineValue) return {typedForRuntime(id.name, *inlineValue), true};
            // `place$index` - the local this turn of the loop named so.
            if (std::optional<std::string> spliced = spliceName(id.name, inlineEnv)) {
                return {edit<ExprIdentifier>(arena, expr, [&](ExprIdentifier& c) { c.name = *spliced; }), true};
            }
            return unchanged;
        }
        case ExprKind::UpperScopeAccess:
        case ExprKind::IntLiteral:
        case ExprKind::DoubleLiteral:
        case ExprKind::StringLiteral:
        case ExprKind::BoolLiteral:
        case ExprKind::CharLiteral:
        case ExprKind::TupleLit:
        case ExprKind::TupleAccess:
        case ExprKind::VariantLit: return unchanged;
        // Folding must not drop the seal.
        case ExprKind::Seal: {
            Exprs value = foldExpr(cast<ExprSeal>(expr).value, program);
            if (!value.second) return unchanged;
            return {edit<ExprSeal>(arena, expr, [&](auto& n) { n.value = value.first; }), true};
        }
        case ExprKind::IfExpr: {
            const ExprIfExpr& i = cast<ExprIfExpr>(expr);
            Exprs condition = foldExpr(i.condition, program);
            Exprs thenExpr = foldExpr(i.thenExpr, program);
            Exprs elseExpr = foldExpr(i.elseExpr, program);
            // One of a `when`'s own cases is met, or its last branch would be taken for what it does not match.
            bool met = i.cases.empty() || std::any_of(i.cases.begin(), i.cases.end(), [&](const Expr& one) {
                const ExprBoolLiteral* same = as<ExprBoolLiteral>(foldExpr(make(arena, ExprBinary{i.subject, TokenType::EQUAL_EQUAL, one, i.line}), program).first);
                return same && same->value;
            });
            if (const ExprBoolLiteral* b = as<ExprBoolLiteral>(condition.first); b && met) return {b->value ? thenExpr.first : elseExpr.first, true};
            return {edit<ExprIfExpr>(arena, expr, [&](auto& n) {
                        n.condition = condition.first;
                        n.thenExpr = thenExpr.first;
                        n.elseExpr = elseExpr.first;
                        if (n.subject) n.subject = foldExpr(n.subject, program).first;
                        for (Expr& one : n.cases) one = foldExpr(one, program).first;
                    }),
                    condition.second || thenExpr.second || elseExpr.second};
        }
        case ExprKind::CatchExpr: {
            const ExprCatchExpr& c = cast<ExprCatchExpr>(expr);
            Exprs inner = foldExpr(c.expr, program);
            Exprs fallback = foldExpr(c.fallback, program);
            if (!inner.second && !fallback.second) return unchanged;
            return {edit<ExprCatchExpr>(arena, expr, [&](auto& n) {
                        n.expr = inner.first;
                        n.fallback = fallback.first;
                    }),
                    true};
        }
        // A lambda body is a block like any other.
        case ExprKind::Lambda: {
            const ExprLambda& lambda = cast<ExprLambda>(expr);
            std::vector<std::string> discarded;
            OrderedSet<std::string> outside = enclosingClosures;
            for (const Param& p : lambda.params) {
                if (is<TypeRefFunction>(p.type)) enclosingClosures.add(p.name);
            }
            for (const std::string& name : closuresDeclaredIn(lambda.body)) enclosingClosures.add(name);
            Stmts body = foldScopedBody(lambda.body, program, activeErrors ? *activeErrors : discarded);
            enclosingClosures = std::move(outside);
            if (!body.second) return unchanged;
            return {edit<ExprLambda>(arena, expr, [&](auto& n) { n.body = std::move(body.first); }), true};
        }
        case ExprKind::SafeMember: {
            const ExprSafeMember& s = cast<ExprSafeMember>(expr);
            // `(reflect X).scope?.label` / `?.isInline` - fold the safe terminal.
            if (Expr folded = foldScopeTerminal(s.target, s.name, program, s.line)) return {folded, true};
            return unchanged;
        }
        case ExprKind::NullCoalesce: {
            const ExprNullCoalesce& n = cast<ExprNullCoalesce>(expr);
            Exprs left = foldExpr(n.left, program);
            if (is<ExprNullLiteral>(left.first)) return {foldExpr(n.right, program).first, true};
            if (isConstant(left.first)) return {left.first, true};
            if (!left.second) return unchanged;
            return {edit<ExprNullCoalesce>(arena, expr, [&](auto& c) { c.left = left.first; }), true};
        }
        case ExprKind::Cast: {
            const ExprCast& c = cast<ExprCast>(expr);
            Exprs inner = foldExpr(c.expr, program);
            Expr candidate = inner.second ? Expr(edit<ExprCast>(arena, expr, [&](auto& n) { n.expr = inner.first; })) : expr;
            if (std::optional<std::string> text = constantText(candidate)) {
                return {make(arena, ExprStringLiteral{*text, c.line, c.column, c.length}), true};
            }
            return {candidate, inner.second};
        }
        // `T is Number` where `T` is bound to a concrete type: conformance decides it here.
        case ExprKind::IsCheck: {
            const ExprIsCheck& c = cast<ExprIsCheck>(expr);
            const ExprIdentifier* subject = as<ExprIdentifier>(c.expr);
            std::optional<bool> decided = subject ? conformanceOf(subject->name, c.typeName, program) : std::nullopt;
            if (decided) return {make(arena, ExprBoolLiteral{*decided, c.line, c.column}), true};
            return unchanged;
        }
        case ExprKind::NamedArg: {
            Exprs value = foldExpr(cast<ExprNamedArg>(expr).value, program);
            // `.(m$r$c: value)` - the field named may splice compile-time values.
            std::optional<std::string> spliced = spliceName(cast<ExprNamedArg>(expr).name, inlineEnv);
            if (!value.second && !spliced) return unchanged;
            return {edit<ExprNamedArg>(arena, expr, [&](auto& n) {
                        n.value = value.first;
                        if (spliced) n.name = *spliced;
                    }),
                    true};
        }
        case ExprKind::MapLit: {
            bool changed = false;
            std::vector<std::pair<Expr, Expr>> entries;
            for (const auto& [k, v] : cast<ExprMapLit>(expr).entries) {
                Exprs key = foldExpr(k, program);
                Exprs value = foldExpr(v, program);
                changed = changed || key.second || value.second;
                entries.emplace_back(key.first, value.first);
            }
            if (!changed) return unchanged;
            return {edit<ExprMapLit>(arena, expr, [&](auto& n) { n.entries = std::move(entries); }), true};
        }
        case ExprKind::Alloc: {
            Exprs v = foldExpr(cast<ExprAlloc>(expr).value, program);
            if (!v.second) return unchanged;
            return {edit<ExprAlloc>(arena, expr, [&](auto& n) { n.value = v.first; }), true};
        }
        case ExprKind::Deref: {
            Exprs v = foldExpr(cast<ExprDeref>(expr).target, program);
            if (!v.second) return unchanged;
            return {edit<ExprDeref>(arena, expr, [&](auto& n) { n.target = v.first; }), true};
        }
        case ExprKind::Isolated: {
            Exprs v = foldExpr(cast<ExprIsolated>(expr).value, program);
            if (!v.second) return unchanged;
            return {edit<ExprIsolated>(arena, expr, [&](auto& n) { n.value = v.first; }), true};
        }
        case ExprKind::Await: {
            Exprs v = foldExpr(cast<ExprAwait>(expr).value, program);
            if (!v.second) return unchanged;
            return {edit<ExprAwait>(arena, expr, [&](auto& n) { n.value = v.first; }), true};
        }
        case ExprKind::Spread: {
            Exprs v = foldExpr(cast<ExprSpread>(expr).array, program);
            if (!v.second) return unchanged;
            return {edit<ExprSpread>(arena, expr, [&](auto& n) { n.array = v.first; }), true};
        }
        case ExprKind::NullLiteral:
        case ExprKind::Inject: return unchanged;
        case ExprKind::TryPropagate: {
            Exprs inner = foldExpr(cast<ExprTryPropagate>(expr).expr, program);
            if (!inner.second) return unchanged;
            return {edit<ExprTryPropagate>(arena, expr, [&](auto& n) { n.expr = inner.first; }), true};
        }
        case ExprKind::Range: {
            const ExprRange& r = cast<ExprRange>(expr);
            Exprs from = foldExpr(r.from, program);
            Exprs to = foldExpr(r.to, program);
            if (!from.second && !to.second) return unchanged;
            return {edit<ExprRange>(arena, expr, [&](auto& n) {
                        n.from = from.first;
                        n.to = to.first;
                    }),
                    true};
        }
        case ExprKind::ArrayLiteral: {
            auto [elements, changed] = foldArguments(cast<ExprArrayLiteral>(expr).elements, program);
            if (!changed) return unchanged;
            return {edit<ExprArrayLiteral>(arena, expr, [&, folded = std::move(elements)](auto& n) { n.elements = folded; }), true};
        }
        case ExprKind::Index: {
            const ExprIndex& i = cast<ExprIndex>(expr);
            Exprs target = foldExpr(i.target, program);
            Exprs index = foldExpr(i.index, program);
            if (!target.second && !index.second) return unchanged;
            return {edit<ExprIndex>(arena, expr, [&](auto& n) {
                        n.target = target.first;
                        n.index = index.first;
                    }),
                    true};
        }
        case ExprKind::Member: return foldMember(cast<ExprMember>(expr), expr, program);
        case ExprKind::MethodCall: {
            const ExprMethodCall& m = cast<ExprMethodCall>(expr);
            Exprs target = foldExpr(m.target, program);
            auto [args, changed] = foldArguments(m.args, program);
            if (!target.second && !changed) return unchanged;
            return {edit<ExprMethodCall>(arena, expr, [&, folded = std::move(args)](auto& n) {
                        n.target = target.first;
                        n.args = folded;
                    }),
                    true};
        }
        case ExprKind::StringTemplate: {
            const ExprStringTemplate& t = cast<ExprStringTemplate>(expr);
            bool changed = false;
            std::vector<StringTemplatePart> parts;
            for (const StringTemplatePart& part : t.parts) {
                if (part.isLiteral) {
                    parts.push_back(part);
                    continue;
                }
                Exprs folded = foldExpr(part.expr, program);
                if (folded.second) changed = true;
                parts.push_back(folded.second ? exprPart(folded.first) : part);
            }
            Expr candidate = changed ? Expr(edit<ExprStringTemplate>(arena, expr, [&](auto& n) { n.parts = std::move(parts); })) : expr;
            if (std::optional<std::string> text = constantText(candidate)) {
                return {make(arena, ExprStringLiteral{*text, t.line, t.column, t.length}), true};
            }
            return {candidate, changed};
        }
        // Macros are expanded before CTCE; unreachable.
        case ExprKind::MetaInvoke:
        case ExprKind::Slice: return unchanged;
        default: AZORA_UNREACHABLE();
    }
}

/** `reflect<X>.hasAnnot<D>`: whether [query]'s declaration carries the decorator it names. */
Expr CtfeEvaluator::decoratorAnswer(const ExprCall& call, const Program& program) {
    std::optional<std::string> decoratorName;
    if (call.typeArgs.size() == 1) decoratorName = displayName(call.typeArgs[0]);
    if (!decoratorName || call.args.size() != 1) {
        if (activeErrors) activeErrors->push_back("line " + str(call.line) + ": hasAnnot requires exactly one receiver and decorator type");
        return make(arena, ExprBoolLiteral{false, call.line, call.column});
    }
    std::optional<DecoratorMetadata::Site> site = DecoratorMetadata::findSite(call.args[0], reflectionTypes, program);
    if (!site) {
        if (activeErrors) activeErrors->push_back("line " + str(call.line) + ": hasAnnot receiver is not compile-time declaration metadata");
        return make(arena, ExprBoolLiteral{false, call.line, call.column});
    }
    bool knownDecorator = false;
    for (const TopLevel& item : program.items) {
        const TopLevelDeco* deco = as<TopLevelDeco>(item);
        if (deco && deco->name == *decoratorName) {
            knownDecorator = true;
            break;
        }
    }
    if (!knownDecorator) {
        if (activeErrors) activeErrors->push_back("line " + str(call.line) + ": unknown decorator '" + *decoratorName + "' in hasAnnot");
        return make(arena, ExprBoolLiteral{false, call.line, call.column});
    }
    bool applied = DecoratorMetadata::findApplied(*site, *decoratorName, program).has_value();
    return make(arena, ExprBoolLiteral{applied, call.line, call.column});
}

/** `reflect<X>.annotMeta<D>.field`: what the declaration's decorator was given for the field [member] names. */
Expr CtfeEvaluator::decoratorValue(const ExprMember& member, const ExprCall& query, const Program& program) {
    std::optional<std::string> decoratorName;
    if (query.typeArgs.size() == 1) decoratorName = displayName(query.typeArgs[0]);
    std::optional<DecoratorMetadata::Site> site;
    if (query.args.size() == 1) site = DecoratorMetadata::findSite(query.args[0], reflectionTypes, program);
    std::optional<DecoratorMetadata::Applied> applied;
    if (site && decoratorName) applied = DecoratorMetadata::findApplied(*site, *decoratorName, program);
    std::string shownName = decoratorName ? *decoratorName : "null";
    if (!applied) {
        if (activeErrors) activeErrors->push_back("line " + str(member.line) + ": decorator '" + shownName + "' is not applied to this declaration");
        return make(arena, ExprBoolLiteral{false, member.line, member.column});
    }
    Expr value = DecoratorMetadata::fieldValue(arena, *applied, member.name);
    if (!value) {
        if (activeErrors) {
            activeErrors->push_back("line " + str(member.line) + ": decorator '" + shownName + "' has no field '" + member.name +
                                    "' or the field has no value");
        }
        return make(arena, ExprBoolLiteral{false, member.line, member.column});
    }
    return foldCompileTimeExpr(value, program).first;
}

CtfeEvaluator::Exprs CtfeEvaluator::foldCall(const ExprCall& call, const Expr& expr, const Program& program) {
    if (compileTimeDepth > 0 && call.callee == "__hasAnnot") {
        // Asked of a type parameter of the inline function being folded, it is answered in each place the function is put in.
        const ExprIdentifier* asked = call.args.size() == 1 ? as<ExprIdentifier>(call.args[0]) : nullptr;
        if (asked && openTypeParams.count(asked->name)) return {expr, false};
        return {decoratorAnswer(call, program), true};
    }
    // `Vec(inline for i in 0..<N { … })` supplies one argument per iteration.
    auto [newArgs, anyChanged] = foldArguments(call.args, program);
    if (enclosingClosures.contains(call.callee)) {
        return {edit<ExprCall>(arena, expr, [&, args = std::move(newArgs)](auto& n) { n.args = args; }), anyChanged};
    }
    // A call of constants is worked out here, at the types its parameters state.
    // Where a local has the function's name only its type says which of the two is called, so run-time code makes the call.
    bool allConst = std::all_of(newArgs.begin(), newArgs.end(), [&](const Expr& a) { return isConstant(a); });
    // Inline declarations still specialize at their call sites. In watch mode
    // a normal call with literal (or zero) arguments must also reach dispatch.
    bool mayFold = !keepRuntimeCalls || compileTimeDepth > 0 || functionNamed(program, call.callee, true);
    if (allConst && mayFold && (compileTimeDepth > 0 || !enclosingNames.contains(call.callee))) {
        Expr value = tryEvalCall(call.callee, newArgs, program, call.line, call.typeArgs);
        // `func limit(): Long? = 5`: `5` alone does not say it is a `Long`, so run-time code makes the call.
        if (value && losesOptionalWidth(call.callee, value, program)) value = Expr{};
        if (value && answersForArguments(call, expr, newArgs, program)) {
            Expr result = typedCallResult(call, value, program);
            table.semanticFacts.folded(result, call);
            return {result, true};
        }
    }
    // An `inline func` used as a value is inlined here; this is what binds its const type parameters.
    // Inlining removes the call before the type resolver sees it, so the arguments are judged here
    // the same way a folded call's are. A refused call stays written, and the resolver reports it.
    if (functionNamed(program, call.callee, true) && !answersForArguments(call, expr, newArgs, program)) {
        return {edit<ExprCall>(arena, expr, [&, args = std::move(newArgs)](auto& n) { n.args = args; }), anyChanged};
    }
    if (Expr inlined = inlineCallAsExpression(call, newArgs, program)) {
        table.semanticFacts.folded(inlined, call);
        return {inlined, true};
    }
    return {edit<ExprCall>(arena, expr, [&, args = std::move(newArgs)](auto& n) { n.args = args; }), anyChanged};
}

/**
 * Whether [call] may be folded or inlined at [args]. A folded or inlined call is gone before the type
 * resolver runs, so it answers for its arguments here, by what the resolver says of the call written
 * with them. One it refuses stays a call, which the resolver then refuses where it is written; where
 * the value is wanted now (an `inline` binding, condition or range), nothing would be left to refuse,
 * so the refusal is reported here. Before symbols are collected there is nothing to judge against
 * yet: the call folds, and answers once they are (refusalsOfEarlyFolds).
 */
bool CtfeEvaluator::answersForArguments(const ExprCall& call, const Expr& expr, const std::vector<Expr>& args, const Program& program) {
    TypeRef stated = nodeId(expr) == statedFor ? statedType : TypeRef{};
    if (beforeCollection) {
        ExprCall written = call;
        written.args = args;
        earlyFolds.push_back(EarlyFold{make(arena, std::move(written)), stated});
        return true;
    }
    std::optional<std::vector<std::string>> refusals = argumentRefusals(call, args, stated, program);
    if (!refusals || refusals->empty()) return true;
    // An `inline func` left standing may be refused for not being inlined, or never reach the
    // resolver if another refusal already stopped the pass, so its argument refusals are reported here.
    const FunctionSymbol* function = table.lookupFunction(call.callee);
    bool inlined = function && function->isInline;
    if ((compileTimeDepth > 0 || inlined) && !foldingCode && activeErrors) {
        for (const std::string& refusal : *refusals) {
            if (!contains(*activeErrors, refusal)) activeErrors->push_back(refusal);
        }
    }
    return false;
}

/**
 * What the type resolver says of [call] written with [args], [stated] the type asked of its result
 * (none: nothing is asked). Only what the call is given is judged: where it is written is the
 * resolver's to judge, when the call reaches it. None when [call] names no collected function.
 */
std::optional<std::vector<std::string>> CtfeEvaluator::argumentRefusals(const ExprCall& call, const std::vector<Expr>& args, const TypeRef& stated,
                                                                       const Program& program) {
    if (!table.lookupFunction(call.callee)) return std::nullopt;
    ExprCall copy = call;
    copy.args = args;
    copy.inferredTypeArgs = std::nullopt;
    ExprCall* written = make(arena, std::move(copy));
    TypeResolver resolver(arena, table);
    resolver.program = &program;
    resolver.reactiveContext = true;
    resolver.testContext = true;
    // A generic `inline func` is refused as a call that was not put in place; judging its
    // arguments is the question here, so the probe treats the call as already in that body.
    if (const FunctionSymbol* function = table.lookupFunction(call.callee); function && function->isInline) {
        resolver.inInlineFunction = true;
    }
    if (stated) {
        if (IrType wanted = resolver.tryResolveType(stated, call.line)) resolver.seedExpectedValue(Expr(written), wanted);
        resolver.errors.clear();
    }
    // Locals of the body being folded are not in the table yet; the probe needs their types
    // to judge an argument that is a name rather than a constant.
    table.pushScope();
    for (const auto& [name, type] : enclosingArgTypes) {
        if (!type) continue;
        VariableSymbol symbol;
        symbol.name = name;
        symbol.type = type;
        symbol.mutable_ = true;
        table.defineVariable(std::move(symbol));
    }
    bool recording = std::exchange(table.semanticFacts.enabled, false);
    resolver.resolveFunctionCall(*written);
    table.semanticFacts.enabled = recording;
    table.popScope();
    std::vector<std::string> refusals;
    for (const std::string& error : resolver.errors) {
        // A name the probe could not place is not an argument refusal: the later resolver sees it.
        if (startsWith(error, "warning:") || contains(error, "undefined variable")) continue;
        if (!contains(refusals, error)) refusals.push_back(error);
    }
    return refusals;
}

/** Records the parameter types of the function whose body is being folded. */
void CtfeEvaluator::rememberParameters(const FuncDecl& decl, const Program& program) {
    TypeResolver resolver(arena, table);
    resolver.program = &program;
    for (const Param& param : decl.params) {
        if (IrType type = resolver.tryResolveType(param.type, decl.line)) enclosingArgTypes.set(param.name, type);
    }
}

/** The type a binding states, or the type a literal or a known name already has. */
IrType CtfeEvaluator::argumentTypeOf(const TypeAnnotation& annotation, const Expr& initializer, const Program& program) {
    if (annotation.isExplicit()) {
        TypeResolver resolver(arena, table);
        resolver.program = &program;
        return resolver.tryResolveType(annotation.ref, 0);
    }
    if (!initializer) return IrType{};
    switch (initializer.kind()) {
        case ExprKind::IntLiteral: return IrTypes::intType();
        case ExprKind::DoubleLiteral: return IrTypes::floatType();
        case ExprKind::BoolLiteral: return IrTypes::boolean();
        case ExprKind::StringLiteral: return IrTypes::string();
        case ExprKind::CharLiteral: return IrTypes::charType();
        case ExprKind::Identifier: {
            const IrType* known = enclosingArgTypes.get(cast<ExprIdentifier>(initializer).name);
            return known ? *known : IrType{};
        }
        case ExprKind::Grouping: return argumentTypeOf(annotation, cast<ExprGrouping>(initializer).expr, program);
        default: return IrType{};
    }
}

/** Records a local so a later call in the same body can judge an argument that names it. */
void CtfeEvaluator::rememberLocal(const std::string& name, const TypeAnnotation& annotation, const Expr& initializer, const Program& program) {
    if (IrType type = argumentTypeOf(annotation, initializer, program)) enclosingArgTypes.set(name, type);
}

/** What the calls folded before symbol collection, judged now, are refused for. */
std::vector<std::string> CtfeEvaluator::refusalsOfEarlyFolds(const Program& program) {
    std::vector<std::string> refusals;
    for (const EarlyFold& fold : earlyFolds) {
        std::optional<std::vector<std::string>> found = argumentRefusals(*fold.call, fold.call->args, fold.stated, program);
        if (!found) continue;
        for (const std::string& refusal : *found) {
            if (!contains(refusals, refusal)) refusals.push_back(refusal);
        }
    }
    return refusals;
}

CtfeEvaluator::Exprs CtfeEvaluator::foldMember(const ExprMember& member, const Expr& expr, const Program& program) {
    // `m.m$r$c` - a member name may splice compile-time values.
    if (std::optional<std::string> spliced = spliceName(member.name, inlineEnv)) {
        Exprs target = foldExpr(member.target, program);
        return {edit<ExprMember>(arena, expr, [&](auto& n) {
                    n.target = target.first;
                    n.name = *spliced;
                }),
                true};
    }
    if (Expr folded = foldScopeTerminal(member.target, member.name, program, member.line)) return {folded, true};
    const ExprCall* metadataQuery = as<ExprCall>(member.target);
    if (compileTimeDepth > 0 && metadataQuery && metadataQuery->callee == "__annotMeta") {
        return {decoratorValue(member, *metadataQuery, program), true};
    }
    Exprs target = foldExpr(member.target, program);
    if (member.name == "name" && is<ExprMember>(target.first) && isConstant(target.first)) {
        if (!AzStdlib::checkBridgeProperty("std.core.Enum", member.name, member.line, "String", activeErrors)) return {expr, false};
        return {stringLiteral(arena, cast<ExprMember>(target.first).name, member.line), true};
    }
    if (!target.second) return {expr, false};
    return {edit<ExprMember>(arena, expr, [&](auto& n) { n.target = target.first; }), true};
}

// -- Constant folding helpers -----------------------------------------------------

Expr CtfeEvaluator::typedForRuntime(const std::string& name, const Expr& value) {
    const TypeRef* written = inlineTypes.get(name);
    return written ? asRuntimeLiteral(value, *written) : value;
}

/** An argument as the body it is put in reads it: a literal at the type its parameter states. */
Expr CtfeEvaluator::asDeclaredValue(const Expr& argument, const TypeRef& declared) {
    Expr value = asDeclaredLiteral(argument, declared);
    return is<ExprIntLiteral>(value) && integerNameOf(declared) != kUnknownInteger ? asRuntimeLiteral(value, declared) : value;
}

/** [value], a literal that run-time code reads as a [written]: only an `Int` is what its digits alone say. */
Expr CtfeEvaluator::asRuntimeLiteral(const Expr& value, const TypeRef& written) {
    if (compileTimeDepth > 0) return value;
    const TypeRefNamed* declared = as<TypeRefNamed>(written);
    if (!declared) return value;
    if (!declared->args.empty() || !numericTypes().count(declared->name)) return value;
    if (is<ExprIntLiteral>(value) && declared->name == "Int") return value;
    if (!is<ExprIntLiteral>(value) && !is<ExprDoubleLiteral>(value)) return value;
    ExprCast c;
    c.expr = value;
    c.targetType = written;
    c.line = lineOf(value);
    return make(arena, std::move(c));
}

Expr CtfeEvaluator::typedCallResult(const ExprCall& call, const Expr& value, const Program& program) {
    if (compileTimeDepth > 0) return value;
    const FuncDecl* decl = functionNamed(program, call.callee);
    if (!decl || !decl->returnType.isExplicit()) return value;
    TypeRef returned = typeStatedBy(decl->returnType.ref, *decl, call.typeArgs);
    const TypeRefNamed* declared = as<TypeRefNamed>(returned);
    if (!declared) return value;
    if (!declared->args.empty() || !numericTypes().count(declared->name)) return value;
    if (is<ExprIntLiteral>(value) && declared->name == "Int") return value;
    if (!is<ExprIntLiteral>(value) && !is<ExprDoubleLiteral>(value)) return value;
    ExprCast c;
    c.expr = value;
    c.targetType = returned;
    c.line = lineOf(value);
    return make(arena, std::move(c));
}

/** Whether [value], what the call of [name] comes to, is a number of an optional type that its digits do not say. */
bool CtfeEvaluator::losesOptionalWidth(const std::string& name, const Expr& value, const Program& program) {
    if (compileTimeDepth > 0 || (!is<ExprIntLiteral>(value) && !is<ExprDoubleLiteral>(value))) return false;
    const FuncDecl* decl = functionNamed(program, name);
    if (!decl || !decl->returnType.isExplicit()) return false;
    const TypeRefNullable* optional = as<TypeRefNullable>(decl->returnType.ref);
    const TypeRefNamed* held = optional ? as<TypeRefNamed>(optional->inner) : nullptr;
    return held && held->name != (is<ExprIntLiteral>(value) ? "Int" : "Float");
}

bool CtfeEvaluator::isConstant(const Expr& expr) {
    switch (expr.kind()) {
        case ExprKind::IntLiteral:
        case ExprKind::DoubleLiteral:
        case ExprKind::StringLiteral:
        case ExprKind::BoolLiteral:
        case ExprKind::CharLiteral: return true;
        case ExprKind::Member: {
            const ExprMember& m = cast<ExprMember>(expr);
            const ExprIdentifier* target = as<ExprIdentifier>(m.target);
            if (!target) return false;
            const std::vector<std::string>* variants = table.lookupEnum(target->name);
            return variants && contains(*variants, m.name);
        }
        case ExprKind::Call: {
            const ExprCall& c = cast<ExprCall>(expr);
            return c.callee == "__defaultLogLevel" && c.args.empty();
        }
        default: return false;
    }
}

Expr CtfeEvaluator::traceLevel(const Expr& level, int32_t line) {
    if (level) return level;
    const std::vector<std::string>* variants = table.lookupEnum("LogLevel");
    std::string first = variants && !variants->empty() ? variants->front() : "Debug";
    Expr target = make(arena, ExprIdentifier{"LogLevel", line});
    return make(arena, ExprMember{target, first, line});
}

std::optional<std::string> CtfeEvaluator::traceLevelName(const Expr& level) {
    const std::vector<std::string>* variants = table.lookupEnum("LogLevel");
    switch (level.kind()) {
        case ExprKind::Member: {
            const ExprMember& m = cast<ExprMember>(level);
            const ExprIdentifier* target = as<ExprIdentifier>(m.target);
            if (target && target->name == "LogLevel" && variants && contains(*variants, m.name)) return m.name;
            return std::nullopt;
        }
        case ExprKind::StringLiteral: {
            const std::string& value = cast<ExprStringLiteral>(level).value;
            if (variants && contains(*variants, value)) return value;
            return std::nullopt;
        }
        case ExprKind::Call: {
            const ExprCall& c = cast<ExprCall>(level);
            if (c.callee == "__defaultLogLevel" && c.args.empty() && variants && !variants->empty()) return variants->front();
            return std::nullopt;
        }
        default: return std::nullopt;
    }
}

std::optional<std::string> CtfeEvaluator::enumQualifiedName(const Expr& expr) {
    const ExprMember* member = as<ExprMember>(expr);
    if (!member) return std::nullopt;
    const ExprIdentifier* target = as<ExprIdentifier>(member->target);
    if (!target) return std::nullopt;
    const std::vector<std::string>* variants = table.lookupEnum(target->name);
    if (variants && contains(*variants, member->name)) return target->name + "." + member->name;
    return std::nullopt;
}

std::optional<std::string> CtfeEvaluator::constantText(const Expr& expr) {
    switch (expr.kind()) {
        case ExprKind::StringLiteral: return cast<ExprStringLiteral>(expr).value;
        case ExprKind::IntLiteral: return str((long long)cast<ExprIntLiteral>(expr).value);
        case ExprKind::DoubleLiteral: return doubleText(cast<ExprDoubleLiteral>(expr).value);
        case ExprKind::BoolLiteral: return str(cast<ExprBoolLiteral>(expr).value);
        case ExprKind::CharLiteral: {
            std::string out;
            appendCodePoint(out, (uint32_t)cast<ExprCharLiteral>(expr).value);
            return out;
        }
        case ExprKind::Member: return enumQualifiedName(expr);
        case ExprKind::Call: {
            const ExprCall& c = cast<ExprCall>(expr);
            if (c.callee != "__defaultLogLevel" || !c.args.empty()) return std::nullopt;
            const std::vector<std::string>* variants = table.lookupEnum("LogLevel");
            if (!variants || variants->empty()) return std::nullopt;
            return "LogLevel." + variants->front();
        }
        case ExprKind::Grouping: return constantText(cast<ExprGrouping>(expr).expr);
        case ExprKind::Cast: {
            const ExprCast& c = cast<ExprCast>(expr);
            if (displayName(c.targetType) == "String") return constantText(c.expr);
            return std::nullopt;
        }
        case ExprKind::StringTemplate: {
            std::string out;
            for (const StringTemplatePart& part : cast<ExprStringTemplate>(expr).parts) {
                if (part.isLiteral) {
                    out += part.text;
                } else {
                    std::optional<std::string> text = constantText(part.expr);
                    if (!text) return std::nullopt;
                    out += *text;
                }
            }
            return out;
        }
        default: return std::nullopt;
    }
}

// -- Scope reflection (`(reflect X).enclosingScope.label` / `.isInline`) ----------

std::optional<CtfeEvaluator::ReflectNode> CtfeEvaluator::evalReflectNode(const Expr& expr, const Program& program) {
    switch (expr.kind()) {
        case ExprKind::Grouping: return evalReflectNode(cast<ExprGrouping>(expr).expr, program);
        case ExprKind::Call: {
            const ExprCall& c = cast<ExprCall>(expr);
            if (c.callee != "__reflect" || c.args.size() != 1) return std::nullopt;
            const ExprIdentifier* id = as<ExprIdentifier>(c.args[0]);
            if (!id) return std::nullopt;
            return ReflectNode{false, id->name, nullptr};
        }
        case ExprKind::Member: {
            const ExprMember& m = cast<ExprMember>(expr);
            return stepReflectScope(evalReflectNode(m.target, program), m.name, program);
        }
        case ExprKind::SafeMember: {
            const ExprSafeMember& m = cast<ExprSafeMember>(expr);
            return stepReflectScope(evalReflectNode(m.target, program), m.name, program);
        }
        default: return std::nullopt;
    }
}

std::optional<CtfeEvaluator::ReflectNode> CtfeEvaluator::stepReflectScope(const std::optional<ReflectNode>& base, const std::string& member,
                                                                         const Program& program) {
    // `reflect<T>.enclosingScope` (`scope` is a keyword, so the member is spelled out).
    if (member != "enclosingScope") return std::nullopt;
    if (!base) return std::nullopt;
    if (!base->isScope) {
        const ScopeMeta* meta = program.scopes.get(base->name);
        return ReflectNode{true, "", meta ? meta : &globalScope()};
    }
    return ReflectNode{true, "", base->meta ? base->meta->parent : nullptr};
}

Expr CtfeEvaluator::foldScopeTerminal(const Expr& target, const std::string& member, const Program& program, int32_t line) {
    if (member != "label" && member != "isInline") return Expr{};
    std::optional<ReflectNode> node = evalReflectNode(target, program);
    if (!node || !node->isScope) return Expr{};
    if (member == "label") {
        if (node->meta && node->meta->label) return stringLiteral(arena, *node->meta->label, line);
        return nullLiteral();
    }
    if (node->meta) return boolLiteral(arena, node->meta->isInline, line);
    return nullLiteral();
}

Expr CtfeEvaluator::tryFoldBinary(const Expr& left, TokenType op, const Expr& right, int32_t line) {
    // Int op Int
    if (const ExprIntLiteral* l = as<ExprIntLiteral>(left)) {
        if (const ExprIntLiteral* r = as<ExprIntLiteral>(right)) {
            // A literal states no width; the fold holds only while the value is exact.
            if (l->magnitude || l->text || r->magnitude || r->text) return Expr{};
            int64_t a = l->value;
            int64_t b = r->value;
            switch (op) {
                case TokenType::PLUS: {
                    int64_t sum = kadd(a, b);
                    return ((a ^ sum) & (b ^ sum)) >= 0 ? Expr(intLiteral(arena, sum, line)) : Expr{};
                }
                case TokenType::MINUS: {
                    int64_t diff = ksub(a, b);
                    return ((a ^ b) & (a ^ diff)) >= 0 ? Expr(intLiteral(arena, diff, line)) : Expr{};
                }
                case TokenType::STAR: {
                    int64_t product = kmul(a, b);
                    bool exact = a == 0 || (kdiv(product, a) == b && !(a == -1 && b == INT64_MIN));
                    return exact ? Expr(intLiteral(arena, product, line)) : Expr{};
                }
                case TokenType::SLASH:
                    return b != 0 && !(a == INT64_MIN && b == -1) ? Expr(intLiteral(arena, kdiv(a, b), line)) : Expr{};
                case TokenType::PERCENT: return b != 0 ? Expr(intLiteral(arena, krem(a, b), line)) : Expr{};
                case TokenType::EQUAL_EQUAL: return boolLiteral(arena, a == b, line);
                case TokenType::BANG_EQUAL: return boolLiteral(arena, a != b, line);
                case TokenType::LESS: return boolLiteral(arena, a < b, line);
                case TokenType::LESS_EQUAL: return boolLiteral(arena, a <= b, line);
                case TokenType::GREATER: return boolLiteral(arena, a > b, line);
                case TokenType::GREATER_EQUAL: return boolLiteral(arena, a >= b, line);
                default: return Expr{};
            }
        }
    }
    // Double op Double
    if (const ExprDoubleLiteral* l = as<ExprDoubleLiteral>(left)) {
        if (const ExprDoubleLiteral* r = as<ExprDoubleLiteral>(right)) {
            double a = l->value;
            double b = r->value;
            switch (op) {
                case TokenType::PLUS: return doubleLiteral(arena, a + b, line);
                case TokenType::MINUS: return doubleLiteral(arena, a - b, line);
                case TokenType::STAR: return doubleLiteral(arena, a * b, line);
                case TokenType::SLASH: return doubleLiteral(arena, a / b, line);
                case TokenType::EQUAL_EQUAL: return boolLiteral(arena, a == b, line);
                case TokenType::BANG_EQUAL: return boolLiteral(arena, a != b, line);
                case TokenType::LESS: return boolLiteral(arena, a < b, line);
                case TokenType::LESS_EQUAL: return boolLiteral(arena, a <= b, line);
                case TokenType::GREATER: return boolLiteral(arena, a > b, line);
                case TokenType::GREATER_EQUAL: return boolLiteral(arena, a >= b, line);
                default: return Expr{};
            }
        }
    }
    // Bool op Bool
    if (const ExprBoolLiteral* l = as<ExprBoolLiteral>(left)) {
        if (const ExprBoolLiteral* r = as<ExprBoolLiteral>(right)) {
            switch (op) {
                case TokenType::AND_AND: return boolLiteral(arena, l->value && r->value, line);
                case TokenType::OR_OR: return boolLiteral(arena, l->value || r->value, line);
                case TokenType::EQUAL_EQUAL: return boolLiteral(arena, l->value == r->value, line);
                case TokenType::BANG_EQUAL: return boolLiteral(arena, l->value != r->value, line);
                default: return Expr{};
            }
        }
    }
    // String op String
    if (const ExprStringLiteral* l = as<ExprStringLiteral>(left)) {
        if (const ExprStringLiteral* r = as<ExprStringLiteral>(right)) {
            switch (op) {
                case TokenType::PLUS: return stringLiteral(arena, l->value + r->value, line);
                case TokenType::EQUAL_EQUAL: return boolLiteral(arena, l->value == r->value, line);
                case TokenType::BANG_EQUAL: return boolLiteral(arena, l->value != r->value, line);
                default: return Expr{};
            }
        }
    }
    // String * Int, Int * String
    if (op == TokenType::STAR) {
        const ExprStringLiteral* ls = as<ExprStringLiteral>(left);
        const ExprIntLiteral* ri = as<ExprIntLiteral>(right);
        if (ls && ri) return stringLiteral(arena, repeated(ls->value, ktoInt(ri->value)), line);
        const ExprIntLiteral* li = as<ExprIntLiteral>(left);
        const ExprStringLiteral* rs = as<ExprStringLiteral>(right);
        if (li && rs) return stringLiteral(arena, repeated(rs->value, ktoInt(li->value)), line);
    }
    return Expr{};
}

Expr CtfeEvaluator::tryFoldUnary(TokenType op, const Expr& operand, int32_t line) {
    // The suffix is the literal's declared width: a 128-bit literal is negated on its digits.
    if (op == TokenType::MINUS) {
        if (const ExprIntLiteral* i = as<ExprIntLiteral>(operand)) {
            ExprIntLiteral n;
            n.value = kneg(i->value);
            n.line = line;
            if (i->text) n.text = "-" + *i->text;
            if (i->magnitude) n.magnitude = "-" + *i->magnitude;
            return make(arena, std::move(n));
        }
        if (const ExprDoubleLiteral* d = as<ExprDoubleLiteral>(operand)) return doubleLiteral(arena, -d->value, line);
    }
    if (op == TokenType::PLUS && (is<ExprIntLiteral>(operand) || is<ExprDoubleLiteral>(operand))) return operand;
    if (op == TokenType::BANG) {
        if (const ExprBoolLiteral* b = as<ExprBoolLiteral>(operand)) return boolLiteral(arena, !b->value, line);
    }
    return Expr{};
}

Expr CtfeEvaluator::asDeclaredLiteral(const Expr& arg, const TypeRef& declared) {
    const TypeRefNamed* named = as<TypeRefNamed>(declared);
    if (!named) return arg;
    if (named->name != "Double" && named->name != "Float" && named->name != "Quad") return arg;
    if (const ExprIntLiteral* i = as<ExprIntLiteral>(arg)) return doubleLiteral(arena, (double)i->value, i->line);
    if (const ExprUnary* u = as<ExprUnary>(arg)) {
        const ExprIntLiteral* i = as<ExprIntLiteral>(u->operand);
        if (u->op == TokenType::MINUS && i) return doubleLiteral(arena, -(double)i->value, u->line);
    }
    return arg;
}

/** Statements one call may run while it is worked out at compile time; a longer one is left to run time. */
static constexpr int32_t kStepsPerCall = 100000;

/**
 * Whether [value] is one that [type] can hold. Literals alone (an empty name) take the width they
 * land in, which is judged there; a type nothing is known of holds what an `Int` does.
 */
static bool holdsInteger(const std::string& type, int64_t value) {
    if (type.empty() || type == "Long" || type == "Cent") return true;
    if (type == "Int" || type == kUnknownInteger) return value >= INT32_MIN && value <= INT32_MAX;
    if (type == "ULong" || type == "UCent") return value >= 0;
    if (type == "UInt") return value >= 0 && value <= UINT32_MAX;
    if (type == "Short") return value >= INT16_MIN && value <= INT16_MAX;
    if (type == "UShort") return value >= 0 && value <= UINT16_MAX;
    if (type == "Byte") return value >= INT8_MIN && value <= INT8_MAX;
    if (type == "UByte") return value >= 0 && value <= UINT8_MAX;
    return false;
}

/**
 * [value], held in a [type], shifted by [count] as it would be when it runs, or none where that is not known here: a
 * count outside the width stops the program, and literals alone (an empty name) take a width only where they land.
 */
static std::optional<int64_t> shiftedInteger(const std::string& type, int64_t value, TokenType op, int64_t count) {
    static const std::unordered_map<std::string, int32_t> widths = {{"Byte", 8},  {"UByte", 8}, {"Short", 16}, {"UShort", 16},
                                                                    {"Int", 32},  {"UInt", 32}, {"Long", 64},  {"ULong", 64}};
    if (type.empty()) {
        // The same at every width that holds both what is shifted and what comes of it.
        if (value < 0 || count < 0 || count >= 31 || !holdsInteger("Int", value)) return std::nullopt;
        int64_t shifted = op == TokenType::SHIFT_LEFT ? kshl(value, (int32_t)count) : kshr(value, (int32_t)count);
        return holdsInteger("Int", shifted) ? std::optional<int64_t>(shifted) : std::nullopt;
    }
    auto found = widths.find(type);
    if (found == widths.end() || count < 0 || count >= found->second) return std::nullopt;
    int32_t above = 64 - found->second;
    bool isSigned = type[0] != 'U';
    // What the type's own bits say, with the bits above them its sign or zero.
    auto held = [&](int64_t bits) { return isSigned ? kshr(kshl(bits, above), above) : kushr(kshl(bits, above), above); };
    int32_t by = (int32_t)count;
    int64_t shifted = op == TokenType::SHIFT_LEFT    ? held(kshl(value, by))
                      : op == TokenType::SHIFT_RIGHT ? kshr(value, by)
                                                     : held(kushr(kushr(kshl(value, above), above), by));
    return holdsInteger(type, shifted) ? std::optional<int64_t>(shifted) : std::nullopt;
}

/** `&`, `|`, `^` or a shift of two integers, the left one held in a [type] (empty: literals alone say). */
/** `Side.Left == Side.Right`, or `Side.Left == .Right`: whether two cases of an enum are the same one. */
Expr CtfeEvaluator::tryFoldCases(const Expr& left, TokenType op, const Expr& right, int32_t line) {
    if (op != TokenType::EQUAL_EQUAL && op != TokenType::BANG_EQUAL) return Expr{};
    auto ownerOf = [&](const Expr& e) {
        const ExprMember* member = as<ExprMember>(e);
        return member && isConstant(e) ? cast<ExprIdentifier>(member->target).name : std::string();
    };
    std::string owner = ownerOf(left);
    if (owner.empty()) owner = ownerOf(right);
    if (owner.empty()) return Expr{};
    // A case written with a dot is one of the enum the other side names.
    auto caseOf = [&](const Expr& e) {
        const ExprInferredMember* inferred = as<ExprInferredMember>(e);
        if (inferred) return !inferred->ctorArgs && contains(*table.lookupEnum(owner), inferred->name) ? inferred->name : std::string();
        return ownerOf(e) == owner ? cast<ExprMember>(e).name : std::string();
    };
    std::string first = caseOf(left);
    std::string second = caseOf(right);
    if (first.empty() || second.empty()) return Expr{};
    return make(arena, ExprBoolLiteral{(first == second) == (op == TokenType::EQUAL_EQUAL), line, 0});
}

Expr CtfeEvaluator::tryFoldBits(const Expr& left, TokenType op, const Expr& right, const std::string& type, int32_t line) {
    const ExprIntLiteral* l = as<ExprIntLiteral>(left);
    const ExprIntLiteral* r = as<ExprIntLiteral>(right);
    if (!l || !r || l->magnitude || l->text || r->magnitude || r->text) return Expr{};
    switch (op) {
        case TokenType::AMP: return intLiteral(arena, l->value & r->value, line);
        case TokenType::PIPE: return intLiteral(arena, l->value | r->value, line);
        case TokenType::CARET: return intLiteral(arena, l->value ^ r->value, line);
        default: break;
    }
    if (!isShift(op)) return Expr{};
    std::optional<int64_t> shifted = shiftedInteger(type, l->value, op, r->value);
    return shifted ? Expr(intLiteral(arena, *shifted, line)) : Expr{};
}

/** The integer type [type] names, through its aliases, or [kUnknownInteger]. */
std::string CtfeEvaluator::integerNameOf(const TypeRef& type) {
    static const std::unordered_set<std::string> names = {"Byte", "Short", "Int", "Long", "Cent", "UByte", "UShort", "UInt", "ULong", "UCent"};
    TypeRef current = type;
    for (int32_t hops = 0; hops < 8; hops++) {
        const TypeRefNamed* named = as<TypeRefNamed>(current);
        if (!named) return kUnknownInteger;
        if (named->args.empty() && names.count(named->name)) return named->name;
        const TypeRef* target = named->args.empty() ? table.lookupAlias(named->name) : nullptr;
        if (!target) return kUnknownInteger;
        current = *target;
    }
    return kUnknownInteger;
}

/** Whether every character of [text] is one byte, so its size and its characters are what the bytes say. */
static bool isAscii(const std::string& text) {
    return std::all_of(text.begin(), text.end(), [](char c) { return (unsigned char)c < 0x80; });
}

/** [value] as a value of [declared]: a literal at the type stated, or none where that type cannot hold it. */
Expr CtfeEvaluator::heldAs(const Expr& value, const TypeRef& declared) {
    Expr held = asDeclaredLiteral(value, declared);
    const ExprIntLiteral* i = as<ExprIntLiteral>(held);
    return !i || holdsInteger(integerNameOf(declared), i->value) ? held : Expr{};
}

/** The integer type arithmetic in [expr] is done at: empty where only literals say, unknown where two types meet. */
std::string CtfeEvaluator::integerTypeOf(const Expr& expr, const Program& program) {
    auto joined = [](const std::string& a, const std::string& b) {
        if (a.empty() || a == b) return b;
        if (b.empty()) return a;
        auto rank = [](const std::string& type) { return type == "Byte" ? 1 : type == "Short" ? 2 : type == "Int" ? 3 : type == "Long" ? 4 : 0; };
        return rank(a) && rank(b) ? (rank(a) > rank(b) ? a : b) : kUnknownInteger;
    };
    switch (expr.kind()) {
        case ExprKind::Identifier: {
            auto found = integerTypes.find(cast<ExprIdentifier>(expr).name);
            return found == integerTypes.end() ? std::string() : found->second;
        }
        case ExprKind::Grouping: return integerTypeOf(cast<ExprGrouping>(expr).expr, program);
        case ExprKind::Unary: return integerTypeOf(cast<ExprUnary>(expr).operand, program);
        case ExprKind::Binary: {
            const ExprBinary& b = cast<ExprBinary>(expr);
            std::string left = integerTypeOf(b.left, program);
            // A shift is done at what it shifts, whatever the count is.
            return isShift(b.op) ? left : joined(left, integerTypeOf(b.right, program));
        }
        case ExprKind::IfExpr:
            return joined(integerTypeOf(cast<ExprIfExpr>(expr).thenExpr, program), integerTypeOf(cast<ExprIfExpr>(expr).elseExpr, program));
        case ExprKind::Cast: return integerNameOf(cast<ExprCast>(expr).targetType);
        case ExprKind::Call: {
            const FuncDecl* callee = functionNamed(program, cast<ExprCall>(expr).callee);
            return callee && callee->returnType.isExplicit() ? integerNameOf(callee->returnType.ref) : kUnknownInteger;
        }
        default: return std::string();
    }
}

Expr CtfeEvaluator::tryEvalCall(const std::string& name, const std::vector<Expr>& args, const Program& program, int32_t line,
                                const std::vector<TypeRef>& typeArgs /*= {}*/) {
    // A call that never returns at compile time recurses until the stack guard fails it.
    checkStack();
    const FuncDecl* funcDecl = functionNamed(program, name);
    if (!funcDecl) return Expr{};
    // A `scope test` member may only be used from a test.
    if (program.testScopeMembers.contains(name)) return Expr{};
    // Tasks are execution boundaries, not pure value expressions.
    if (funcDecl->isTask || funcDecl->isUnsafe) return Expr{};
    // A failable function can fail, and failure is not a value this evaluator models.
    if (funcDecl->returnType.isExplicit() && is<TypeRefFailable>(funcDecl->returnType.ref)) return Expr{};
    if (isRuntimeIntrinsic(name)) return Expr{};
    // A variadic parameter is bound at runtime to an array of the trailing arguments.
    for (const Param& p : funcDecl->params) {
        if (p.variadic) return Expr{};
    }
    // arg count mismatch - let TypeResolver report it
    if (args.size() != funcDecl->params.size()) return Expr{};
    // A const type parameter is part of the environment.
    Env env;
    Env constArguments = constTypeArguments(*funcDecl, typeArgs);
    if (constArguments.size() != funcDecl->constParams.size()) return Expr{};
    for (const auto& [k, v] : constArguments) env.set(k, v);
    for (size_t i = 0; i < funcDecl->params.size(); i++) {
        env.set(funcDecl->params[i].name, asDeclaredLiteral(args[i], funcDecl->params[i].type));
    }
    std::unordered_map<std::string, std::string> callerTypes;
    std::swap(callerTypes, integerTypes);
    int32_t callerSteps = stepsLeft;
    if (interpreting == 0) {
        stepsLeft = kStepsPerCall;
        // A loop is run here only where compile time is asked for; elsewhere it is the program's to run.
        loopsAsked = funcDecl->isInline || (compileTimeDepth > 0 && !foldingCode);
    }
    interpreting++;
    Finally restore{[&] {
        std::swap(callerTypes, integerTypes);
        if (--interpreting == 0) stepsLeft = callerSteps;
    }};
    // An argument its parameter cannot hold is the resolver's to refuse, in the call written with it:
    // the value is only what stands here until then, so nothing is asked of its width.
    bool refused = false;
    for (const Param& p : funcDecl->params) {
        const ExprIntLiteral* value = as<ExprIntLiteral>(*env.get(p.name));
        if (!value) continue;
        std::string type = integerNameOf(p.type);
        bool held = holdsInteger(type, value->value);
        refused = refused || (!held && type != kUnknownInteger);
        integerTypes[p.name] = held ? type : std::string("Long");
    }
    BodyOutcome outcome = interpretBody(funcDecl->body, env, program, line);
    if (outcome.kind != BodyOutcome::Kind::Returned) return Expr{};
    if (refused || !funcDecl->returnType.isExplicit() || integerNameOf(funcDecl->returnType.ref) == kUnknownInteger) return outcome.value;
    return heldAs(outcome.value, funcDecl->returnType.ref);
}

CtfeEvaluator::BodyOutcome CtfeEvaluator::interpretBody(const std::vector<Stmt>& body, Env& env, const Program& program, int32_t line) {
    // A new local, at the type it states or its value's own.
    auto bind = [&](const std::string& name, const Expr& initializer, const TypeRef& stated = {}) -> bool {
        Expr value = evalExpr(initializer, env, program);
        if (value && stated) value = heldAs(value, stated);
        if (!value) return false;
        std::string type = stated ? integerNameOf(stated) : integerTypeOf(initializer, program);
        if (const ExprIntLiteral* i = as<ExprIntLiteral>(value)) {
            // Literals alone make an `Int`, or a `Long` where they need one.
            if (type.empty()) type = holdsInteger("Int", i->value) ? "Int" : "Long";
            if (!holdsInteger(type, i->value)) return false;
        }
        integerTypes[name] = type;
        env.set(name, value);
        return true;
    };
    // A value for a local there is, at the type it was declared with.
    auto assign = [&](const std::string& name, const Expr& written) -> bool {
        Expr value = evalExpr(written, env, program);
        const Expr* before = env.get(name);
        if (!value || !before || value.kind() != before->kind()) return false;
        if (const ExprIntLiteral* i = as<ExprIntLiteral>(value); i && !holdsInteger(integerTypes[name], i->value)) return false;
        env.set(name, value);
        return true;
    };
    // One turn of a loop: true to go on, false with [out] set where the loop, or the whole body, ends.
    auto turn = [&](const std::vector<Stmt>& loop, std::optional<BodyOutcome>& out) -> bool {
        BodyOutcome result = interpretBody(loop, env, program, line);
        if (result.kind == BodyOutcome::Kind::FellThrough || result.kind == BodyOutcome::Kind::Continued) return true;
        if (result.kind != BodyOutcome::Kind::Broke) out = result;
        return false;
    };
    auto branchOf = [&](const Expr& condition, const std::vector<Stmt>& thenBranch, const std::optional<std::vector<Stmt>>& elseBranch,
                        std::optional<BodyOutcome>& out) -> bool {
        // Returns false to continue with the next statement; sets [out] to return.
        Expr cond = evalExpr(condition, env, program);
        const ExprBoolLiteral* b = as<ExprBoolLiteral>(cond);
        if (!cond || !b) {
            out = BodyOutcome::unknown();
            return true;
        }
        const std::vector<Stmt>* branch = b->value ? &thenBranch : (elseBranch ? &*elseBranch : nullptr);
        if (!branch) return false;
        BodyOutcome result = interpretBody(*branch, env, program, line);
        if (result.kind != BodyOutcome::Kind::FellThrough) {
            out = result;
            return true;
        }
        return false;
    };
    for (const Stmt& stmt : body) {
        std::optional<BodyOutcome> out;
        if (--stepsLeft < 0) return BodyOutcome::unknown();
        switch (stmt.kind()) {
            case StmtKind::Import: break;
            case StmtKind::For: {
                const StmtFor& s = cast<StmtFor>(stmt);
                const ExprRange* range = as<ExprRange>(s.iterable);
                if (!loopsAsked || !range || s.step || s.indexName || s.label) return BodyOutcome::unknown();
                const ExprIntLiteral* from = as<ExprIntLiteral>(evalExpr(range->from, env, program));
                const ExprIntLiteral* to = as<ExprIntLiteral>(evalExpr(range->to, env, program));
                if (!from || !to) return BodyOutcome::unknown();
                std::string type = s.declaredType ? integerNameOf(s.declaredType) : integerTypeOf(range->to, program);
                if (type.empty()) type = "Int";
                if (!holdsInteger(type, from->value) || !holdsInteger(type, to->value)) return BodyOutcome::unknown();
                // More turns than statements left would only be given up later.
                int64_t turns = to->value > from->value ? to->value - from->value : from->value - to->value;
                if (turns > stepsLeft) return BodyOutcome::unknown();
                for (int64_t i : constantProgression(*range, from->value, to->value)) {
                    env.set(s.name, intLiteral(arena, i, s.line));
                    integerTypes[s.name] = type;
                    if (--stepsLeft < 0) return BodyOutcome::unknown();
                    if (!turn(s.body, out)) break;
                }
                if (out) return *out;
                break;
            }
            case StmtKind::While: {
                const StmtWhile& s = cast<StmtWhile>(stmt);
                if (!loopsAsked || s.label) return BodyOutcome::unknown();
                while (true) {
                    const ExprBoolLiteral* again = as<ExprBoolLiteral>(evalExpr(s.condition, env, program));
                    if (!again || --stepsLeft < 0) return BodyOutcome::unknown();
                    if (!again->value || !turn(s.body, out)) break;
                }
                if (out) return *out;
                break;
            }
            case StmtKind::Break:
                if (cast<StmtBreak>(stmt).label || cast<StmtBreak>(stmt).value) return BodyOutcome::unknown();
                return BodyOutcome::broke();
            case StmtKind::Continue:
                if (cast<StmtContinue>(stmt).label) return BodyOutcome::unknown();
                return BodyOutcome::continued();
            case StmtKind::VarDecl:
                if (!bind(cast<StmtVarDecl>(stmt).name, cast<StmtVarDecl>(stmt).initializer, cast<StmtVarDecl>(stmt).type.ref)) return BodyOutcome::unknown();
                break;
            case StmtKind::FinDecl:
                if (!bind(cast<StmtFinDecl>(stmt).name, cast<StmtFinDecl>(stmt).initializer, cast<StmtFinDecl>(stmt).type.ref)) return BodyOutcome::unknown();
                break;
            case StmtKind::LetDecl:
                if (!bind(cast<StmtLetDecl>(stmt).name, cast<StmtLetDecl>(stmt).initializer, cast<StmtLetDecl>(stmt).type.ref)) return BodyOutcome::unknown();
                break;
            case StmtKind::InlineFin:
                if (!bind(cast<StmtInlineFin>(stmt).name, cast<StmtInlineFin>(stmt).initializer)) return BodyOutcome::unknown();
                break;
            case StmtKind::InlineLet:
                if (!bind(cast<StmtInlineLet>(stmt).name, cast<StmtInlineLet>(stmt).initializer)) return BodyOutcome::unknown();
                break;
            case StmtKind::InlineVar:
                if (!bind(cast<StmtInlineVar>(stmt).name, cast<StmtInlineVar>(stmt).initializer)) return BodyOutcome::unknown();
                break;
            case StmtKind::Assignment:
                if (!assign(cast<StmtAssignment>(stmt).name, cast<StmtAssignment>(stmt).value)) return BodyOutcome::unknown();
                break;
            case StmtKind::InlineAssignment:
                if (!bind(cast<StmtInlineAssignment>(stmt).name, cast<StmtInlineAssignment>(stmt).value)) return BodyOutcome::unknown();
                break;
            case StmtKind::Return: {
                const StmtReturn& s = cast<StmtReturn>(stmt);
                Expr value = s.value ? evalExpr(s.value, env, program) : Expr{};
                return value ? BodyOutcome::returned(value) : BodyOutcome::unknown();
            }
            case StmtKind::If: {
                const StmtIf& s = cast<StmtIf>(stmt);
                if (branchOf(s.condition, s.thenBranch, s.elseBranch, out)) return *out;
                break;
            }
            case StmtKind::InlineIf: {
                const StmtInlineIf& s = cast<StmtInlineIf>(stmt);
                if (branchOf(s.condition, s.thenBranch, s.elseBranch, out)) return *out;
                break;
            }
            case StmtKind::DeepInlineIf: {
                const StmtDeepInlineIf& s = cast<StmtDeepInlineIf>(stmt);
                if (branchOf(s.condition, s.thenBranch, s.elseBranch, out)) return *out;
                break;
            }
            case StmtKind::InlineFor: {
                const StmtInlineFor& s = cast<StmtInlineFor>(stmt);
                const ExprRange* range = as<ExprRange>(s.iterable);
                if (!range) return BodyOutcome::unknown();
                const ExprIntLiteral* from = as<ExprIntLiteral>(evalExpr(range->from, env, program));
                if (!from) return BodyOutcome::unknown();
                int64_t start = from->value;
                const ExprIntLiteral* to = as<ExprIntLiteral>(evalExpr(range->to, env, program));
                if (!to) return BodyOutcome::unknown();
                for (int64_t i : constantProgression(*range, start, to->value)) {
                    env.set(s.name, intLiteral(arena, i, s.line));
                    BodyOutcome result = interpretBody(s.body, env, program, line);
                    if (result.kind != BodyOutcome::Kind::FellThrough) return result;
                }
                break;
            }
            case StmtKind::InlineBlock:
            case StmtKind::DeepInlineBlock:
            case StmtKind::Scope: {
                const std::vector<Stmt>& inner = is<StmtInlineBlock>(stmt)       ? cast<StmtInlineBlock>(stmt).body
                                                 : is<StmtDeepInlineBlock>(stmt) ? cast<StmtDeepInlineBlock>(stmt).body
                                                                                 : cast<StmtScope>(stmt).body;
                BodyOutcome result = interpretBody(inner, env, program, line);
                if (result.kind != BodyOutcome::Kind::FellThrough) return result;
                break;
            }
            // In CTCE interpretation, noinline is just pass-through
            case StmtKind::NoInline: {
                BodyOutcome result = interpretBody({cast<StmtNoInline>(stmt).stmt}, env, program, line);
                if (result.kind != BodyOutcome::Kind::FellThrough) return result;
                break;
            }
            case StmtKind::InlineAssert: {
                Expr cond = evalExpr(cast<StmtInlineAssert>(stmt).condition, env, program);
                if (!cond) return BodyOutcome::unknown();
                const ExprBoolLiteral* b = as<ExprBoolLiteral>(cond);
                if (b && !b->value) return BodyOutcome::unknown();
                break;
            }
            // no-op during interpretation
            case StmtKind::InlineTrace: break;
            // Side effects, runtime storage, control flow: not evaluable at compile time.
            default: return BodyOutcome::unknown();
        }
    }
    return BodyOutcome::fellThrough();
}

Expr CtfeEvaluator::evalExpr(const Expr& expr, const Env& env, const Program& program) {
    auto lookup = [&](const std::string& name) -> Expr {
        const Expr* value = env.get(name);
        return value ? *value : Expr{};
    };
    // Arithmetic that leaves its type's range wraps when it runs, so it is left to.
    auto inRange = [&](const Expr& value) -> Expr {
        const ExprIntLiteral* i = as<ExprIntLiteral>(value);
        return !i || holdsInteger(integerTypeOf(expr, program), i->value) ? value : Expr{};
    };
    switch (expr.kind()) {
        case ExprKind::InferredMember: {
            const ExprInferredMember& m = cast<ExprInferredMember>(expr);
            return m.scopeRead ? lookup(m.scopeRead->name) : Expr{};
        }
        case ExprKind::IntLiteral:
        case ExprKind::DoubleLiteral:
        case ExprKind::StringLiteral:
        case ExprKind::BoolLiteral:
        case ExprKind::CharLiteral: return expr;
        case ExprKind::Identifier: return lookup(cast<ExprIdentifier>(expr).name);
        case ExprKind::UpperScopeAccess: return lookup(cast<ExprUpperScopeAccess>(expr).name);
        case ExprKind::Grouping: return evalExpr(cast<ExprGrouping>(expr).expr, env, program);
        case ExprKind::TryPropagate: return evalExpr(cast<ExprTryPropagate>(expr).expr, env, program);
        // A seal says who may write the field; the value is what it wraps.
        case ExprKind::Seal: return evalExpr(cast<ExprSeal>(expr).value, env, program);
        case ExprKind::IfExpr: {
            const ExprIfExpr& i = cast<ExprIfExpr>(expr);
            Expr condition = evalExpr(i.condition, env, program);
            const ExprBoolLiteral* b = as<ExprBoolLiteral>(condition);
            if (!b) return Expr{};
            return b->value ? evalExpr(i.thenExpr, env, program) : evalExpr(i.elseExpr, env, program);
        }
        case ExprKind::Unary: {
            const ExprUnary& u = cast<ExprUnary>(expr);
            Expr operand = evalExpr(u.operand, env, program);
            if (!operand) return Expr{};
            return inRange(tryFoldUnary(u.op, operand, u.line));
        }
        // A string's size and characters, where a character is a byte.
        case ExprKind::Member: {
            const ExprMember& m = cast<ExprMember>(expr);
            const ExprStringLiteral* text = m.name == "size" ? as<ExprStringLiteral>(evalExpr(m.target, env, program)) : nullptr;
            return text && isAscii(text->value) ? Expr(intLiteral(arena, (int64_t)text->value.size(), m.line)) : Expr{};
        }
        case ExprKind::Index: {
            const ExprIndex& i = cast<ExprIndex>(expr);
            const ExprStringLiteral* text = as<ExprStringLiteral>(evalExpr(i.target, env, program));
            const ExprIntLiteral* at = as<ExprIntLiteral>(evalExpr(i.index, env, program));
            if (!text || !at || !isAscii(text->value) || at->value < 0 || at->value >= (int64_t)text->value.size()) return Expr{};
            return make(arena, ExprCharLiteral{(int32_t)text->value[(size_t)at->value], i.line});
        }
        case ExprKind::Cast: {
            const ExprCast& c = cast<ExprCast>(expr);
            Expr value = evalExpr(c.expr, env, program);
            if (const ExprCharLiteral* character = as<ExprCharLiteral>(value)) value = intLiteral(arena, character->value, c.line);
            else if (!is<ExprIntLiteral>(value)) return Expr{};
            std::string target = integerNameOf(c.targetType);
            return target != kUnknownInteger && holdsInteger(target, cast<ExprIntLiteral>(value).value) ? value : Expr{};
        }
        case ExprKind::Binary: {
            const ExprBinary& b = cast<ExprBinary>(expr);
            Expr left = evalExpr(b.left, env, program);
            if (!left) return Expr{};
            // `.Case` is known by the side that names its enum.
            Expr right = is<ExprInferredMember>(b.right) ? b.right : evalExpr(b.right, env, program);
            if (!right) return Expr{};
            if (Expr compared = tryFoldCases(left, b.op, right, b.line)) return compared;
            if (const ExprCharLiteral* l = as<ExprCharLiteral>(left)) {
                const ExprCharLiteral* r = as<ExprCharLiteral>(right);
                if (!r) return Expr{};
                return tryFoldBinary(intLiteral(arena, l->value, b.line), b.op, intLiteral(arena, r->value, b.line), b.line);
            }
            const ExprIntLiteral* l = as<ExprIntLiteral>(left);
            const ExprIntLiteral* r = as<ExprIntLiteral>(right);
            if (l && r && !l->magnitude && !l->text && !r->magnitude && !r->text) {
                if (isShift(b.op) || b.op == TokenType::AMP || b.op == TokenType::PIPE || b.op == TokenType::CARET) {
                    return tryFoldBits(left, b.op, right, integerTypeOf(b.left, program), b.line);
                }
                // A `Long` wraps at the width the literals are kept in, as it does when it runs.
                if (integerTypeOf(expr, program) == "Long") {
                    if (b.op == TokenType::PLUS) return intLiteral(arena, kadd(l->value, r->value), b.line);
                    if (b.op == TokenType::MINUS) return intLiteral(arena, ksub(l->value, r->value), b.line);
                    if (b.op == TokenType::STAR) return intLiteral(arena, kmul(l->value, r->value), b.line);
                }
            }
            return inRange(tryFoldBinary(left, b.op, right, b.line));
        }
        case ExprKind::Call: {
            const ExprCall& c = cast<ExprCall>(expr);
            std::vector<Expr> evalArgs;
            for (const Expr& a : c.args) {
                Expr value = evalExpr(a, env, program);
                if (!value) return Expr{};
                evalArgs.push_back(value);
            }
            return tryEvalCall(c.callee, evalArgs, program, c.line);
        }
        // Everything else is not a compile-time value.
        default: return Expr{};
    }
}

}  // namespace azora
