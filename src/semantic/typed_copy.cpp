// Copies of generic functions at given types (see typed_copy.h).
#include "semantic/typed_copy.h"

#include "frontend/ast_rewriter.h"
#include "semantic/type_function_evaluator.h"

namespace azora {

TypedCopy typedCopy(Arena& arena, const FuncDecl& written, const FunctionSymbol& symbol, const std::string& name,
                    const std::vector<TypeRef>& arguments, const std::vector<TypeFunctionDecl>& typeFunctions) {
    OrderedMap<std::string, TypeRef> bound;
    OrderedMap<std::string, int64_t> numbers;
    for (size_t i = 0; i < written.typeParams.size() && i < arguments.size(); i++) {
        bound.set(written.typeParams[i], arguments[i]);
        const TypeRefConst* number = as<TypeRefConst>(arguments[i]);
        if (number && written.constParams.contains(written.typeParams[i])) numbers.set(written.typeParams[i], number->value);
    }
    AstRewriter rewriter(arena);
    rewriter.onTypeRef = [&](AstRewriter& rw, const TypeRef& ref) {
        const TypeRefNamed* named = as<TypeRefNamed>(ref);
        if (const TypeRef* argument = named && named->args.empty() ? bound.get(named->name) : nullptr) return *argument;
        TypeRef typed = rw.baseTypeRef(ref);
        const TypeRefNamed* applied = as<TypeRefNamed>(typed);
        // `promote<T, U>` is a type once `T` and `U` are.
        return applied && !applied->args.empty() ? TypeFunctionEvaluator::resolve(arena, typed, typeFunctions) : typed;
    };
    rewriter.onExpr = [&](AstRewriter& rw, const Expr& e) -> Expr {
        const ExprIdentifier* id = as<ExprIdentifier>(e);
        if (const int64_t* number = id ? numbers.get(id->name) : nullptr) return make(arena, ExprIntLiteral{*number, id->line, id->column});
        Expr copied = rw.baseExpr(e);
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
    TypedCopy out{written, symbol};
    FuncDecl& copy = out.decl;
    copy.name = name;
    copy.typeParams.clear();
    copy.constParams = {};
    copy.whereClause = Expr{};
    copy.params = rewriter.params(copy.params);
    copy.returnType = rewriter.typeAnnotation(copy.returnType);
    copy.body = rewriter.stmts(copy.body);
    FunctionSymbol& typed = out.symbol;
    typed.name = name;
    typed.typeParams.clear();
    typed.whereClause = Expr{};
    typed.paramTypeRefs.clear();
    for (size_t i = 0; i < copy.params.size(); i++) {
        typed.paramTypeRefs.push_back(copy.params[i].type);
        if (i < typed.params.size()) typed.params[i].second = IrTypes::resolve(arena, copy.params[i].type);
        if (copy.params[i].defaultValue) typed.defaults.set((int32_t)i, copy.params[i].defaultValue);
    }
    if (copy.returnType.isExplicit()) {
        typed.returnTypeRef = copy.returnType.ref;
        typed.returnType = IrTypes::resolve(arena, copy.returnType.ref);
    }
    return out;
}

}  // namespace azora
