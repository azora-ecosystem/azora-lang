// Copies of generic functions at given types (see typed_copy.h).
#include "semantic/typed_copy.h"

#include "frontend/ast_rewriter.h"
#include "ir/mangling.h"
#include "semantic/constraints.h"
#include "semantic/type_function_evaluator.h"

namespace azora {

namespace {

/**
 * Has [rewriter] write [bound] for type parameters and [numbers] for constant ones. A buffer of what one of [shared] is keeps erased
 * slots: the members of a generic pack have it in common, whether they are copied or not. All three outlive the rewriter.
 */
void giveTypes(AstRewriter& rewriter, const OrderedMap<std::string, TypeRef>& bound, const OrderedMap<std::string, int64_t>& numbers,
               const std::vector<TypeFunctionDecl>& typeFunctions, const OrderedMap<std::string, TypeRef>& shared) {
    Arena& arena = rewriter.arena;
    rewriter.onTypeRef = [&](AstRewriter& rw, const TypeRef& ref) -> TypeRef {
        const TypeRefNamed* named = as<TypeRefNamed>(ref);
        if (const TypeRef* argument = named && named->args.empty() ? bound.get(named->name) : nullptr) return *argument;
        TypeRef typed = rw.baseTypeRef(ref);
        const TypeRefPointer* buffer = as<TypeRefPointer>(ref);
        if (TypeRef slot = buffer ? erasedSlot(arena, buffer->inner, shared) : TypeRef{}) {
            TypeRefPointer erased = cast<TypeRefPointer>(typed);
            erased.stored = slot;
            return make(arena, std::move(erased));
        }
        const TypeRefNamed* applied = as<TypeRefNamed>(typed);
        // `promote<T, U>` is a type once `T` and `U` are.
        return applied && !applied->args.empty() ? TypeFunctionEvaluator::resolve(arena, typed, typeFunctions) : typed;
    };
    rewriter.onExpr = [&](AstRewriter& rw, const Expr& e) -> Expr {
        const ExprIdentifier* id = as<ExprIdentifier>(e);
        if (const int64_t* number = id ? numbers.get(id->name) : nullptr) return make(arena, ExprIntLiteral{*number, id->line, id->column});
        Expr copied = rw.baseExpr(e);
        if (const ExprIsCheck* check = as<ExprIsCheck>(copied)) {
            const TypeRef* asked = bound.get(check->typeName);
            const TypeRefNamed* type = asked ? as<TypeRefNamed>(*asked) : nullptr;
            if (!type) return copied;
            ExprIsCheck typed = *check;
            typed.typeName = type->name;
            typed.typeArgs = type->args;
            return make(arena, std::move(typed));
        }
        // What the checker finds out about these it keeps by their site, and each copy has types of its own.
        if (const ExprLambda* lambda = as<ExprLambda>(copied)) {
            ExprLambda own = *lambda;
            own.site = ExprLambda::nextSite();
            return make(arena, std::move(own));
        }
        if (const ExprInferredMember* member = as<ExprInferredMember>(copied)) {
            ExprInferredMember own = *member;
            own.site = InferredSites::next();
            return make(arena, std::move(own));
        }
        return copied;
    };
}

/** [written] with its `Any`s as type parameters of its own, when the arguments from [first] on, those for [written], say what they hold. */
FuncDecl withAnysNamed(Arena& arena, const FuncDecl& written, const std::vector<TypeRef>& arguments, size_t first) {
    if (arguments.size() <= first + written.typeParams.size()) return written;
    FuncDecl out = written;
    out.typeParams = toldParams(written);
    size_t next = written.typeParams.size();
    for (Param& param : out.params) {
        if (!isAnyRef(param.type)) continue;
        param.told = true;
        TypeRefNamed named;
        named.name = out.typeParams[next++];
        TypeRef own = make(arena, std::move(named));
        const TypeRefReference* lent = as<TypeRefReference>(param.type);
        if (lent) {
            TypeRefReference borrow = *lent;
            borrow.inner = own;
            own = make(arena, std::move(borrow));
        }
        param.type = own;
    }
    return out;
}

/** Gives [out]'s declaration and symbol the types [rewriter] writes. The symbol's first [receivers] parameters are not in the declaration. */
void writeTypes(Arena& arena, TypedCopy& out, AstRewriter& rewriter, size_t receivers) {
    FuncDecl& copy = out.decl;
    copy.typeParams.clear();
    copy.constParams = {};
    copy.whereClause = Expr{};
    copy.params = rewriter.params(copy.params);
    copy.returnType = rewriter.typeAnnotation(copy.returnType);
    copy.body = rewriter.stmts(copy.body);
    FunctionSymbol& typed = out.symbol;
    typed.typeParams.clear();
    typed.whereClause = Expr{};
    typed.paramTypeRefs.assign(receivers, TypeRef{});
    for (size_t i = 0; i < copy.params.size(); i++) {
        typed.paramTypeRefs.push_back(copy.params[i].type);
        if (receivers + i < typed.params.size()) typed.params[receivers + i].second = IrTypes::resolve(arena, copy.params[i].type);
        if (copy.params[i].defaultValue) typed.defaults.set((int32_t)(receivers + i), copy.params[i].defaultValue);
    }
    if (copy.returnType.isExplicit()) {
        typed.returnTypeRef = copy.returnType.ref;
        typed.returnType = IrTypes::resolve(arena, copy.returnType.ref);
    }
}

}  // namespace

bool isAnyRef(const TypeRef& ref) {
    const TypeRefReference* lent = as<TypeRefReference>(ref);
    const TypeRefNamed* named = as<TypeRefNamed>(lent ? lent->inner : ref);
    return named && named->name == "Any" && named->args.empty();
}

std::vector<std::string> toldParams(const FuncDecl& written) {
    std::vector<std::string> params = written.typeParams;
    for (const Param& param : written.params) {
        if (isAnyRef(param.type)) params.push_back(param.name + ": Any");
    }
    return params;
}

TypedCopy typedCopy(Arena& arena, const FuncDecl& source, const FunctionSymbol& symbol, const std::string& name,
                    const std::vector<TypeRef>& arguments, const std::vector<TypeFunctionDecl>& typeFunctions) {
    const FuncDecl written = withAnysNamed(arena, source, arguments, 0);
    OrderedMap<std::string, TypeRef> bound;
    OrderedMap<std::string, int64_t> numbers;
    for (size_t i = 0; i < written.typeParams.size() && i < arguments.size(); i++) {
        bound.set(written.typeParams[i], arguments[i]);
        const TypeRefConst* number = as<TypeRefConst>(arguments[i]);
        if (number && written.constParams.contains(written.typeParams[i])) numbers.set(written.typeParams[i], number->value);
    }
    AstRewriter rewriter(arena);
    OrderedMap<std::string, TypeRef> shared;
    giveTypes(rewriter, bound, numbers, typeFunctions, shared);
    TypedCopy out{written, symbol};
    out.decl.name = name;
    out.symbol.name = name;
    writeTypes(arena, out, rewriter, 0);
    return out;
}

TypedCopy typedMember(Arena& arena, const FuncDecl& source, const FunctionSymbol& symbol, const std::string& owner,
                      const std::vector<std::string>& ownerParams, const std::string& name, const std::vector<TypeRef>& arguments,
                      const std::vector<TypeFunctionDecl>& typeFunctions) {
    const FuncDecl written = withAnysNamed(arena, source, arguments, ownerParams.size());
    std::vector<std::string> params = ownerParams;
    params.insert(params.end(), written.typeParams.begin(), written.typeParams.end());
    OrderedMap<std::string, TypeRef> bound;
    OrderedMap<std::string, int64_t> numbers;
    OrderedMap<std::string, TypeRef> shared;
    TypeRefNamed receiver;
    receiver.name = owner;
    for (size_t i = 0; i < params.size() && i < arguments.size(); i++) {
        bound.set(params[i], arguments[i]);
        if (const TypeRefConst* number = as<TypeRefConst>(arguments[i])) numbers.set(params[i], number->value);
        if (i >= ownerParams.size()) continue;
        receiver.args.push_back(arguments[i]);
        shared.set(params[i], arguments[i]);
    }
    AstRewriter rewriter(arena);
    giveTypes(rewriter, bound, numbers, typeFunctions, shared);
    TypedCopy out{written, symbol};
    out.decl.name = name;
    out.decl.copiedMember = written.name;
    out.decl.receiverArgs = receiver.args;
    out.symbol.name = memberSymbol(owner, out.decl, false);
    writeTypes(arena, out, rewriter, 1);
    TypeRef self = make(arena, std::move(receiver));
    if (!out.symbol.params.empty()) out.symbol.params[0].second = IrTypes::resolve(arena, self);
    out.symbol.paramTypeRefs[0] = self;
    return out;
}

}  // namespace azora
