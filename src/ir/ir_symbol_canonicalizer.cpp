// Canonical IR symbols.
//
// The frontend deliberately uses `__` between source scope segments. Keeping
// that representation out of IR prevents generated symbols from accumulating
// separators during specialization (`__std__tupleOf`), and gives every backend
// one stable spelling to consume.
#include "ir/ir_symbol_canonicalizer.h"

#include "base/text.h"

#include <algorithm>
#include <unordered_map>

namespace azora {
namespace IrSymbolCanonicalizer {

namespace {

/**
 * `a__b` reads as `a_b`, but a longer run keeps one underscore of its own: a
 * module identity joined to a private name (`map___helper`) is not the same
 * declaration as the module's public `map__helper`.
 */
std::string collapseSeparators(const std::string& name) {
    std::string result;
    size_t index = 0;
    while (index < name.size()) {
        if (name[index] != '_') {
            result += name[index];
            index++;
            continue;
        }
        size_t end = index;
        while (end < name.size() && name[end] == '_') end++;
        result += end - index >= 3 ? "__" : "_";
        index = end;
    }
    return result;
}

std::string canonicalNamespace(const std::string& ns) { return collapseSeparators(replaceAll(replaceAll(ns, "::", "_"), ".", "_")); }

std::string canonicalQualifiedName(const std::string& name) {
    if (startsWith(name, "__")) return "__" + collapseSeparators(removePrefix(name, "__"));
    if (contains(name, "__")) return "__" + collapseSeparators(name);
    return name;
}

std::string canonicalTypeName(const std::string& name, const std::optional<std::string>& ns) {
    if (!ns) return canonicalQualifiedName(name);
    std::string qualifier = canonicalNamespace(*ns);
    std::string base = collapseSeparators(removePrefix(name, "__"));
    if (base == qualifier || startsWith(base, qualifier + "_")) return "__" + base;
    return "__" + qualifier + "_" + base;
}

std::optional<std::string> declarationName(const IrTopLevel& item) {
    switch (item.kind()) {
        // A bridge global already carries its exact backend ABI spelling.
        case IrTopLevelKind::Global: {
            const IrTopLevelGlobal& g = cast<IrTopLevelGlobal>(item);
            if (g.exportName) return std::nullopt;
            if (const IrStmtVarDecl* v = as<IrStmtVarDecl>(g.stmt)) return v->name;
            if (const IrStmtFinDecl* f = as<IrStmtFinDecl>(g.stmt)) return f->name;
            if (const IrStmtLetDecl* l = as<IrStmtLetDecl>(g.stmt)) return l->name;
            return std::nullopt;
        }
        case IrTopLevelKind::Func: return cast<IrTopLevelFunc>(item).function.name;
        case IrTopLevelKind::Enum: return cast<IrTopLevelEnum>(item).name;
        case IrTopLevelKind::Struct: return cast<IrTopLevelStruct>(item).name;
        case IrTopLevelKind::Extern: return cast<IrTopLevelExtern>(item).name;
        case IrTopLevelKind::Test:
        case IrTopLevelKind::None:
            return std::nullopt;
    }
    return std::nullopt;
}

struct Canonicalizer {
    Arena& arena;
    OrderedMap<std::string, std::string> typeNames;
    OrderedMap<std::string, std::string> symbolNames;
    /** typeNames ordered longest first, made once. */
    std::vector<std::pair<std::string, std::string>> typesByLength;
    /** Every name symbol() has spelled, with its spelling. */
    std::unordered_map<std::string, std::string> spelled;

    Canonicalizer(Arena& arena, const IrProgram& program, const OrderedMap<std::string, std::string>& typeNamespaces) : arena(arena) {
        auto namespaceOf = [&](const std::string& name) -> std::optional<std::string> {
            const std::string* ns = typeNamespaces.get(name);
            return ns ? std::optional<std::string>(*ns) : std::nullopt;
        };
        for (const std::string& name : program.ownedSlots) typeNames.set(name, canonicalTypeName(name, namespaceOf(name)));
        for (const IrTopLevel& item : program.items) {
            if (const IrTopLevelStruct* s = as<IrTopLevelStruct>(item)) {
                std::optional<std::string> ns = s->namespace_ ? s->namespace_ : namespaceOf(s->name);
                typeNames.set(s->name, canonicalTypeName(s->name, ns));
            } else if (const IrTopLevelEnum* e = as<IrTopLevelEnum>(item)) {
                typeNames.set(e->name, canonicalTypeName(e->name, namespaceOf(e->name)));
            }
        }
        for (const auto& [name, ns] : typeNamespaces) {
            if (!typeNames.contains(name)) typeNames.set(name, canonicalTypeName(name, ns));
        }
        // Longest first, so a type whose name starts with another's is matched before it.
        typesByLength = typeNames.entries;
        std::stable_sort(typesByLength.begin(), typesByLength.end(),
                         [](const auto& a, const auto& b) { return u16len(a.first) > u16len(b.first); });
        for (const IrTopLevel& item : program.items) {
            if (std::optional<std::string> name = declarationName(item)) symbolNames.set(*name, canonicalDeclarationName(*name));
        }
    }

    IrProgram program(const IrProgram& p) {
        IrProgram out = p;
        out.items.clear();
        for (const IrTopLevel& item : p.items) out.items.push_back(topLevel(item));
        out.specTables.clear();
        for (const IrSpecTable& t : p.specTables) out.specTables.push_back(specTable(t));
        OrderedSet<std::string> slots;
        for (const std::string& s : p.ownedSlots) slots.add(symbol(s));
        out.ownedSlots = slots;
        for (auto& [id, described] : out.described) described = type(described);
        for (IrVariantShape& shape : out.variants) {
            shape.name = symbol(shape.name);
            for (IrVariantCase& c : shape.cases) {
                for (IrVariantPayload& payload : c.payloads) {
                    payload.type = type(payload.type);
                    payload.cell = type(payload.cell);
                }
            }
        }
        return out;
    }

    std::vector<IrStmt> stmts(const std::vector<IrStmt>& body) {
        std::vector<IrStmt> out;
        out.reserve(body.size());
        for (const IrStmt& s : body) out.push_back(stmt(s));
        return out;
    }

    std::vector<IrExpr> exprs(const std::vector<IrExpr>& items) {
        std::vector<IrExpr> out;
        out.reserve(items.size());
        for (const IrExpr& e : items) out.push_back(expr(e));
        return out;
    }

    std::vector<IrType> types(const std::vector<IrType>& items) {
        std::vector<IrType> out;
        out.reserve(items.size());
        for (const IrType& t : items) out.push_back(type(t));
        return out;
    }

    std::vector<IrParam> params(const std::vector<IrParam>& items) {
        std::vector<IrParam> out;
        out.reserve(items.size());
        for (const auto& [name, t] : items) out.emplace_back(name, type(t));
        return out;
    }

    IrTopLevel topLevel(const IrTopLevel& item) {
        switch (item.kind()) {
            case IrTopLevelKind::None: return item;
            case IrTopLevelKind::Global: {
                IrTopLevelGlobal c = cast<IrTopLevelGlobal>(item);
                c.stmt = stmt(c.stmt);
                return make(arena, std::move(c));
            }
            case IrTopLevelKind::Func: {
                IrTopLevelFunc c{function(cast<IrTopLevelFunc>(item).function)};
                return make(arena, std::move(c));
            }
            case IrTopLevelKind::Enum: {
                IrTopLevelEnum c = cast<IrTopLevelEnum>(item);
                c.name = symbol(c.name);
                return make(arena, std::move(c));
            }
            case IrTopLevelKind::Test: {
                IrTopLevelTest c = cast<IrTopLevelTest>(item);
                c.body = stmts(c.body);
                return make(arena, std::move(c));
            }
            case IrTopLevelKind::Struct: {
                IrTopLevelStruct c = cast<IrTopLevelStruct>(item);
                c.name = symbol(c.name);
                for (IrField& f : c.fields) {
                    f.type = type(f.type);
                    if (f.ownershipType) f.ownershipType = type(f.ownershipType);
                }
                return make(arena, std::move(c));
            }
            case IrTopLevelKind::Extern: {
                IrTopLevelExtern c = cast<IrTopLevelExtern>(item);
                c.name = symbol(c.name);
                c.params = params(c.params);
                c.returnType = type(c.returnType);
                return make(arena, std::move(c));
            }
        }
        return item;
    }

    IrFunction function(const IrFunction& f) {
        IrFunction c = f;
        c.name = symbol(f.name);
        c.params = params(f.params);
        c.returnType = type(f.returnType);
        c.body = stmts(f.body);
        return c;
    }

    IrSpecTable specTable(const IrSpecTable& t) {
        IrSpecTable c = t;
        c.specName = symbol(t.specName);
        for (IrSpecMethod& m : c.methods) {
            m.paramTypes = types(m.paramTypes);
            m.returnType = type(m.returnType);
        }
        for (IrSpecImpl& impl : c.impls) {
            impl.typeName = symbol(impl.typeName);
            for (auto& [name, function] : impl.methodFuncs) function = symbol(function);
        }
        return c;
    }

    std::optional<std::vector<IrStmt>> optStmts(const std::optional<std::vector<IrStmt>>& body) {
        if (!body) return std::nullopt;
        return stmts(*body);
    }

    IrStmt stmt(const IrStmt& s) {
        switch (s.kind()) {
            case IrStmtKind::None: return s;
            case IrStmtKind::VarDecl: {
                IrStmtVarDecl c = cast<IrStmtVarDecl>(s);
                c.name = symbol(c.name), c.type = type(c.type), c.initializer = expr(c.initializer);
                if (c.dropDescriptor) c.dropDescriptor = expr(c.dropDescriptor);
                return make(arena, std::move(c));
            }
            case IrStmtKind::FinDecl: {
                IrStmtFinDecl c = cast<IrStmtFinDecl>(s);
                c.name = symbol(c.name), c.type = type(c.type), c.initializer = expr(c.initializer);
                return make(arena, std::move(c));
            }
            case IrStmtKind::LetDecl: {
                IrStmtLetDecl c = cast<IrStmtLetDecl>(s);
                c.name = symbol(c.name), c.type = type(c.type), c.initializer = expr(c.initializer);
                return make(arena, std::move(c));
            }
            case IrStmtKind::Assignment: {
                IrStmtAssignment c = cast<IrStmtAssignment>(s);
                c.name = symbol(c.name), c.value = expr(c.value);
                return make(arena, std::move(c));
            }
            case IrStmtKind::Exchange: {
                IrStmtExchange c = cast<IrStmtExchange>(s);
                c.left = expr(c.left), c.right = expr(c.right);
                return make(arena, std::move(c));
            }
            case IrStmtKind::IndexAssign: {
                IrStmtIndexAssign c = cast<IrStmtIndexAssign>(s);
                c.target = expr(c.target), c.index = expr(c.index), c.value = expr(c.value);
                return make(arena, std::move(c));
            }
            case IrStmtKind::MemberAssign: {
                IrStmtMemberAssign c = cast<IrStmtMemberAssign>(s);
                c.target = expr(c.target), c.value = expr(c.value);
                return make(arena, std::move(c));
            }
            case IrStmtKind::Return: {
                IrStmtReturn c = cast<IrStmtReturn>(s);
                if (c.value) c.value = expr(c.value);
                return make(arena, std::move(c));
            }
            case IrStmtKind::ExprStmt: {
                IrStmtExprStmt c = cast<IrStmtExprStmt>(s);
                c.expr = expr(c.expr);
                return make(arena, std::move(c));
            }
            case IrStmtKind::If: {
                IrStmtIf c = cast<IrStmtIf>(s);
                c.condition = expr(c.condition), c.thenBranch = stmts(c.thenBranch), c.elseBranch = optStmts(c.elseBranch);
                return make(arena, std::move(c));
            }
            case IrStmtKind::Scope: {
                IrStmtScope c = cast<IrStmtScope>(s);
                c.body = stmts(c.body);
                return make(arena, std::move(c));
            }
            case IrStmtKind::Assert: {
                IrStmtAssert c = cast<IrStmtAssert>(s);
                c.condition = expr(c.condition), c.message = expr(c.message);
                return make(arena, std::move(c));
            }
            case IrStmtKind::Trace: {
                IrStmtTrace c = cast<IrStmtTrace>(s);
                c.level = expr(c.level), c.message = expr(c.message), c.displayLevel = expr(c.displayLevel);
                return make(arena, std::move(c));
            }
            case IrStmtKind::While: {
                IrStmtWhile c = cast<IrStmtWhile>(s);
                c.condition = expr(c.condition), c.body = stmts(c.body);
                return make(arena, std::move(c));
            }
            case IrStmtKind::For: {
                IrStmtFor c = cast<IrStmtFor>(s);
                c.counter = symbol(c.counter), c.start = expr(c.start), c.end = expr(c.end), c.body = stmts(c.body);
                if (c.step) c.step = expr(c.step);
                if (c.indexName) c.indexName = symbol(*c.indexName);
                return make(arena, std::move(c));
            }
            case IrStmtKind::Loop: {
                IrStmtLoop c = cast<IrStmtLoop>(s);
                c.body = stmts(c.body);
                return make(arena, std::move(c));
            }
            case IrStmtKind::Break:
            case IrStmtKind::Continue:
                return s;
            case IrStmtKind::When: {
                IrStmtWhen c = cast<IrStmtWhen>(s);
                c.scrutinee = expr(c.scrutinee);
                for (IrWhenBranch& b : c.branches) {
                    b.patterns = exprs(b.patterns);
                    b.body = stmts(b.body);
                }
                c.elseBranch = optStmts(c.elseBranch);
                return make(arena, std::move(c));
            }
            case IrStmtKind::Throw: {
                IrStmtThrow c = cast<IrStmtThrow>(s);
                c.value = expr(c.value);
                return make(arena, std::move(c));
            }
            case IrStmtKind::Try: {
                IrStmtTry c = cast<IrStmtTry>(s);
                c.body = stmts(c.body), c.catchBody = optStmts(c.catchBody);
                return make(arena, std::move(c));
            }
            case IrStmtKind::Defer: {
                IrStmtDefer c = cast<IrStmtDefer>(s);
                c.body = stmts(c.body);
                return make(arena, std::move(c));
            }
            case IrStmtKind::Effect: {
                IrStmtEffect c = cast<IrStmtEffect>(s);
                for (std::string& d : c.dependencies) d = symbol(d);
                c.body = stmts(c.body);
                return make(arena, std::move(c));
            }
            case IrStmtKind::Yield: {
                IrStmtYield c = cast<IrStmtYield>(s);
                c.value = expr(c.value);
                return make(arena, std::move(c));
            }
            case IrStmtKind::ForEach: {
                IrStmtForEach c = cast<IrStmtForEach>(s);
                c.elem = symbol(c.elem), c.iterable = expr(c.iterable), c.body = stmts(c.body);
                if (c.indexName) c.indexName = symbol(*c.indexName);
                return make(arena, std::move(c));
            }
        }
        return s;
    }

    IrExpr expr(const IrExpr& e) {
        switch (e.kind()) {
            case IrExprKind::None:
            case IrExprKind::UnitLiteral:
            case IrExprKind::StringLiteral:
            case IrExprKind::BoolLiteral:
            case IrExprKind::CharLiteral:
                return e;
            case IrExprKind::IntLiteral: {
                IrExprIntLiteral c = cast<IrExprIntLiteral>(e);
                c.type = type(c.type);
                return make(arena, std::move(c));
            }
            case IrExprKind::DoubleLiteral: {
                IrExprDoubleLiteral c = cast<IrExprDoubleLiteral>(e);
                c.type = type(c.type);
                return make(arena, std::move(c));
            }
            case IrExprKind::EnumLiteral: {
                const IrExprEnumLiteral& c = cast<IrExprEnumLiteral>(e);
                return irEnumLiteral(arena, symbol(c.enumName), c.variant);
            }
            case IrExprKind::Var: {
                IrExprVar c = cast<IrExprVar>(e);
                c.name = symbol(c.name), c.type = type(c.type);
                return make(arena, std::move(c));
            }
            case IrExprKind::Binary: {
                IrExprBinary c = cast<IrExprBinary>(e);
                c.left = expr(c.left), c.right = expr(c.right), c.type = type(c.type);
                return make(arena, std::move(c));
            }
            case IrExprKind::Unary: {
                IrExprUnary c = cast<IrExprUnary>(e);
                c.operand = expr(c.operand), c.type = type(c.type);
                return make(arena, std::move(c));
            }
            case IrExprKind::IncDec: {
                IrExprIncDec c = cast<IrExprIncDec>(e);
                c.target = &cast<IrExprVar>(expr(IrExpr(c.target)));
                return make(arena, std::move(c));
            }
            case IrExprKind::Call: {
                IrExprCall c = cast<IrExprCall>(e);
                IrType callType = type(c.type);
                std::vector<IrExpr> args = exprs(c.args);
                const IrTypeNamed* named = irAs<IrTypeNamed>(callType);
                if (c.name == "__inject" && named && !args.empty() && is<IrExprStringLiteral>(args[0])) {
                    args[0] = make(arena, IrExprStringLiteral{named->name});
                }
                c.name = symbol(c.name);
                c.args = std::move(args);
                c.type = callType;
                if (c.receiver) c.receiver = expr(c.receiver);
                return make(arena, std::move(c));
            }
            case IrExprKind::ArrayLiteral: {
                IrExprArrayLiteral c = cast<IrExprArrayLiteral>(e);
                c.elements = exprs(c.elements), c.type = type(c.type);
                return make(arena, std::move(c));
            }
            case IrExprKind::MapLit: {
                IrExprMapLit c = cast<IrExprMapLit>(e);
                for (auto& [k, v] : c.entries) {
                    k = expr(k);
                    v = expr(v);
                }
                c.type = type(c.type);
                return make(arena, std::move(c));
            }
            case IrExprKind::SetLit: {
                IrExprSetLit c = cast<IrExprSetLit>(e);
                c.elements = exprs(c.elements), c.type = type(c.type);
                return make(arena, std::move(c));
            }
            case IrExprKind::Index: {
                IrExprIndex c = cast<IrExprIndex>(e);
                c.target = expr(c.target), c.index = expr(c.index), c.type = type(c.type);
                return make(arena, std::move(c));
            }
            case IrExprKind::Member: {
                IrExprMember c = cast<IrExprMember>(e);
                c.target = expr(c.target), c.type = type(c.type);
                return make(arena, std::move(c));
            }
            case IrExprKind::MethodCall: {
                IrExprMethodCall c = cast<IrExprMethodCall>(e);
                c.target = expr(c.target), c.name = symbol(c.name), c.args = exprs(c.args), c.type = type(c.type);
                return make(arena, std::move(c));
            }
            case IrExprKind::StructCtor: {
                IrExprStructCtor c = cast<IrExprStructCtor>(e);
                c.name = symbol(c.name), c.args = exprs(c.args), c.type = type(c.type);
                return make(arena, std::move(c));
            }
            case IrExprKind::StringTemplate: {
                IrExprStringTemplate c = cast<IrExprStringTemplate>(e);
                for (IrTemplatePart& part : c.parts) {
                    if (!part.isLiteral) part.expr = expr(part.expr);
                }
                return make(arena, std::move(c));
            }
            case IrExprKind::TupleLit: {
                IrExprTupleLit c = cast<IrExprTupleLit>(e);
                c.elements = exprs(c.elements), c.type = type(c.type);
                return make(arena, std::move(c));
            }
            case IrExprKind::VariantLit: {
                IrExprVariantLit c = cast<IrExprVariantLit>(e);
                c.elements = exprs(c.elements), c.type = type(c.type);
                return make(arena, std::move(c));
            }
            case IrExprKind::TupleAccess: {
                IrExprTupleAccess c = cast<IrExprTupleAccess>(e);
                c.target = expr(c.target), c.type = type(c.type);
                return make(arena, std::move(c));
            }
            case IrExprKind::CatchExpr: {
                IrExprCatchExpr c = cast<IrExprCatchExpr>(e);
                c.expr = expr(c.expr), c.fallback = expr(c.fallback), c.type = type(c.type);
                return make(arena, std::move(c));
            }
            case IrExprKind::IfExpr: {
                IrExprIfExpr c = cast<IrExprIfExpr>(e);
                c.condition = expr(c.condition), c.thenExpr = expr(c.thenExpr), c.elseExpr = expr(c.elseExpr), c.type = type(c.type);
                return make(arena, std::move(c));
            }
            case IrExprKind::NumCast: {
                IrExprNumCast c = cast<IrExprNumCast>(e);
                c.value = expr(c.value), c.type = type(c.type);
                return make(arena, std::move(c));
            }
            case IrExprKind::EnumToString: {
                IrExprEnumToString c = cast<IrExprEnumToString>(e);
                c.value = expr(c.value);
                return make(arena, std::move(c));
            }
            case IrExprKind::Lambda: {
                IrExprLambda c = cast<IrExprLambda>(e);
                c.params = params(c.params), c.body = stmts(c.body), c.type = type(c.type);
                return make(arena, std::move(c));
            }
            case IrExprKind::SlotPattern: {
                IrExprSlotPattern c = cast<IrExprSlotPattern>(e);
                c.slotName = symbol(c.slotName), c.bindingTypes = types(c.bindingTypes);
                return make(arena, std::move(c));
            }
            case IrExprKind::Await: {
                IrExprAwait c = cast<IrExprAwait>(e);
                c.value = expr(c.value), c.type = type(c.type);
                return make(arena, std::move(c));
            }
            case IrExprKind::Spread: {
                IrExprSpread c = cast<IrExprSpread>(e);
                c.array = expr(c.array);
                return make(arena, std::move(c));
            }
        }
        return e;
    }

    IrType type(const IrType& t) {
        switch (t.kind()) {
            case IrTypeKind::Array: {
                IrTypeArray c = irCast<IrTypeArray>(t);
                c.element = type(c.element);
                return make(arena, std::move(c));
            }
            case IrTypeKind::Map: {
                IrTypeMap c = irCast<IrTypeMap>(t);
                c.key = type(c.key), c.value = type(c.value);
                return make(arena, std::move(c));
            }
            case IrTypeKind::Set: {
                IrTypeSet c = irCast<IrTypeSet>(t);
                c.element = type(c.element);
                return make(arena, std::move(c));
            }
            case IrTypeKind::Function: {
                IrTypeFunction c = irCast<IrTypeFunction>(t);
                c.params = types(c.params), c.ret = type(c.ret), c.receivers = types(c.receivers);
                return make(arena, std::move(c));
            }
            case IrTypeKind::Task: {
                IrTypeTask c = irCast<IrTypeTask>(t);
                c.result = type(c.result);
                return make(arena, std::move(c));
            }
            case IrTypeKind::Tuple: {
                IrTypeTuple c = irCast<IrTypeTuple>(t);
                c.elements = types(c.elements);
                return make(arena, std::move(c));
            }
            case IrTypeKind::Variant: {
                IrTypeVariant c = irCast<IrTypeVariant>(t);
                c.elements = types(c.elements);
                return make(arena, std::move(c));
            }
            case IrTypeKind::Nullable: {
                IrTypeNullable c = irCast<IrTypeNullable>(t);
                c.inner = type(c.inner);
                return make(arena, std::move(c));
            }
            case IrTypeKind::Pointer: {
                IrTypePointer c = irCast<IrTypePointer>(t);
                c.inner = type(c.inner);
                return make(arena, std::move(c));
            }
            case IrTypeKind::Named: {
                IrTypeNamed c = irCast<IrTypeNamed>(t);
                c.name = symbol(c.name), c.args = types(c.args);
                return make(arena, std::move(c));
            }
            default:
                return t;
        }
    }

    std::string symbol(const std::string& name) {
        if (name.empty()) return name;
        if (const std::string* s = symbolNames.get(name)) return *s;
        if (const std::string* t = typeNames.get(name)) return *t;
        if (auto it = spelled.find(name); it != spelled.end()) return it->second;
        std::optional<std::string> derived = canonicalTypeDerivedName(name);
        std::string canonical = derived ? *derived : canonicalQualifiedName(name);
        spelled[name] = canonical;
        return canonical;
    }

    std::string canonicalDeclarationName(const std::string& name) {
        if (const std::string* t = typeNames.get(name)) return *t;
        if (std::optional<std::string> derived = canonicalTypeDerivedName(name)) return *derived;
        return canonicalQualifiedName(name);
    }

    std::optional<std::string> canonicalTypeDerivedName(const std::string& name) {
        for (const auto& [oldType, canonicalType] : typesByLength) {
            std::string singletonPrefix = "__singleton_" + oldType;
            if (startsWith(name, singletonPrefix)) {
                std::string suffix = collapseSeparators(removePrefix(name, singletonPrefix));
                return "__singleton_" + removePrefix(canonicalType, "__") + suffix;
            }
            if (startsWith(name, oldType + "_")) {
                std::string suffix = removePrefix(name, oldType);
                // A type-scoped static keeps the `__` it was named with.
                std::string collapsed = startsWith(suffix, "__") ? "__" + collapseSeparators(removePrefix(suffix, "__")) : collapseSeparators(suffix);
                return canonicalType + collapsed;
            }
        }
        return std::nullopt;
    }
};

}  // namespace

IrProgram canonicalize(Arena& arena, const IrProgram& program, const OrderedMap<std::string, std::string>& typeNamespaces,
                       OrderedMap<std::string, std::string>* functionNames, OrderedMap<std::string, std::string>* declaredTypes) {
    Canonicalizer canonicalizer(arena, program, typeNamespaces);
    IrProgram result = canonicalizer.program(program);
    if (functionNames) {
        for (size_t i = 0; i < program.items.size() && i < result.items.size(); i++) {
            const IrTopLevelFunc* before = as<IrTopLevelFunc>(program.items[i]);
            const IrTopLevelFunc* after = as<IrTopLevelFunc>(result.items[i]);
            if (before && after) functionNames->set(before->function.name, after->function.name);
        }
    }
    if (declaredTypes) {
        for (const auto& [declared, name] : canonicalizer.typeNames.entries) {
            if (name != declared) declaredTypes->set(name, declared);
        }
    }
    return result;
}

}  // namespace IrSymbolCanonicalizer
}  // namespace azora
