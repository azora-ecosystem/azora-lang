// IrGenerator: literals at a width, how values print (Display,
// aggregates, enums, ranges), `Step` walks, range values and trace lifting.
#include "ir/ir_generator.h"

#include "base/failure.h"
#include "base/text.h"
#include "frontend/ast_util.h"
#include "ir/mangling.h"
#include "semantic/member_types.h"
#include "semantic/step_text.h"
#include "semantic/variadic_monomorphizer.h"

namespace azora {

namespace {

/** [text] with every unit outside `[A-Za-z0-9_]` replaced by `_`. */
std::string identifierSafe(const std::string& text) {
    std::string out;
    size_t i = 0;
    while (i < text.size()) {
        unsigned char c = (unsigned char)text[i];
        if (c < 0x80) {
            out += (std::isalnum(c) || c == '_') ? (char)c : '_';
            i++;
            continue;
        }
        size_t length = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2;
        out += length == 4 ? "__" : "_";
        i += length;
    }
    return out;
}

TypeRef namedRef(Arena& arena, const std::string& name) {
    TypeRefNamed n;
    n.name = name;
    return make(arena, std::move(n));
}

}  // namespace

/** `Byte(4)` and `Double(2.5)` - the literal, at the width the type names. */
IrExpr IrGenerator::literalAtWidth(const ExprCall& expr) {
    if (expr.receiver || expr.args.size() != 1) return IrExpr{};
    // The name may be an alias: `Long` is `Int<64>`, and what says it is written as a literal is the type it names.
    const TypeRef* alias = IrTypes::aliases().get(expr.callee);
    const TypeRefNamed* named = alias ? as<TypeRefNamed>(*alias) : nullptr;
    const StructType* st = table.lookupStruct(named ? named->name : expr.callee);
    if (!st || !st->literalKind) return IrExpr{};
    const std::string& kind = *st->literalKind;
    IrType type;
    if (alias) type = IrTypes::resolve(arena, *alias);
    else if (IrTypes::isPrimitiveName(expr.callee)) type = IrTypes::fromName(expr.callee);
    else return IrExpr{};
    const Expr& argument = expr.args[0];
    if (const ExprIntLiteral* i = as<ExprIntLiteral>(argument)) {
        if (kind == Literals::INT || kind == Literals::UINT) return make(arena, IrExprIntLiteral{i->value, type, i->magnitude ? i->magnitude : i->text});
        return IrExpr{};
    }
    if (const ExprDoubleLiteral* d = as<ExprDoubleLiteral>(argument)) {
        if (kind == Literals::REAL) return make(arena, IrExprDoubleLiteral{d->value, type, d->text});
        return IrExpr{};
    }
    return IrExpr{};
}

Expr IrGenerator::defaultTraceLevel(int32_t line) {
    const std::vector<std::string>* levels = table.lookupEnum("LogLevel");
    std::string first = levels && !levels->empty() ? levels->front() : "Debug";
    ExprMember member;
    member.target = make(arena, ExprIdentifier{"LogLevel", line});
    member.name = first;
    member.line = line;
    return make(arena, std::move(member));
}

/** Routes an interpolated pack through its `Display`. */
IrExpr IrGenerator::displayed(const IrExpr& value) {
    const IrTypeNamed* n = irAs<IrTypeNamed>(typeOf(value));
    if (!n) return value;
    if (!table.lookupStruct(n->name)) return value;
    if (!table.conformsTo(n->name, "Display")) return value;
    // The generated member (DisplayDeriver) that builds the `Formatter`, hands it to `display` and returns what was written.
    std::optional<std::string> render = table.lookupMethod(n->name, "__displayString");
    if (!render) return value;
    return call(*render, {value}, IrTypes::string());
}

/** [value] as the text a program shows for it, built here in IR. */
IrExpr IrGenerator::rendered(const IrExpr& value) {
    IrType type = typeOf(value);
    if (const IrTypeNamed* n = irAs<IrTypeNamed>(type)) {
        if (std::optional<std::string> range = renderRangeFunction(*n)) return call(*range, {value}, IrTypes::string());
        return stringifyEnum(displayed(value));
    }
    if (const IrTypeArray* a = irAs<IrTypeArray>(type)) return call(renderArrayFunction(*a), {value}, IrTypes::string());
    if (const IrTypeTuple* t = irAs<IrTypeTuple>(type)) return renderTuple(value, *t);
    if (irIs<IrTypeVector>(type)) return call(Intrinsics::SIMD_TEXT, {value}, IrTypes::string());
    if (irIs<IrTypeAny>(type)) return stringifyEnum(value);
    if (const IrTypeNullable* n = irAs<IrTypeNullable>(type)) {
        // A target writes the rest of what an optional holds itself, or `null`.
        const IrType& held = n->inner;
        const IrTypeNamed* named = irAs<IrTypeNamed>(held);
        bool shows = named && (table.lookupEnum(named->name) || table.conformsTo(named->name, "Display") ||
                               substringAfterLast(named->name, "__") == Intrinsics::RANGE);
        if (shows || irIs<IrTypeArray>(held) || irIs<IrTypeTuple>(held) || irIs<IrTypeVector>(held)) {
            return call(renderOptionalFunction(*n), {value}, IrTypes::string());
        }
    }
    return value;
}

/** One element of an aggregate: text in quotes, a character in single quotes. */
IrTemplatePart IrGenerator::renderedElement(const IrExpr& value) {
    IrType type = typeOf(value);
    if (irIs<IrTypeString>(type)) {
        return irExprPart(make(arena, IrExprStringTemplate{{irLiteralPart("\""), irExprPart(value), irLiteralPart("\"")}}));
    }
    if (irIs<IrTypeChar>(type)) {
        return irExprPart(make(arena, IrExprStringTemplate{{irLiteralPart("'"), irExprPart(value), irLiteralPart("'")}}));
    }
    return irExprPart(rendered(value));
}

/** How a tuple's type reads in its display: `Tuple<Int, Tuple<Int, Int>>`. */
std::string IrGenerator::displayTypeName(const IrType& type) {
    if (const IrTypeTuple* t = irAs<IrTypeTuple>(type)) {
        std::vector<std::string> parts;
        for (const IrType& e : t->elements) parts.push_back(displayTypeName(e));
        return "Tuple<" + join(parts, ", ") + ">";
    }
    return shown(type);
}

IrExpr IrGenerator::renderTuple(const IrExpr& value, const IrTypeTuple& type) {
    std::vector<IrTemplatePart> parts{irLiteralPart(displayTypeName(IrType(const_cast<IrTypeTuple*>(&type))) + "(")};
    for (size_t index = 0; index < type.elements.size(); index++) {
        if (index > 0) parts.push_back(irLiteralPart(", "));
        parts.push_back(renderedElement(make(arena, IrExprTupleAccess{value, (int32_t)index, type.elements[index]})));
    }
    parts.push_back(irLiteralPart(")"));
    return make(arena, IrExprStringTemplate{std::move(parts)});
}

/** The function that writes an optional of [type]: as what it holds is written, or `null`. */
std::string IrGenerator::renderOptionalFunction(const IrTypeNullable& type) {
    IrType optional(const_cast<IrTypeNullable*>(&type));
    std::string name = "__render_optional_" + identifierSafe(MonoNames::mangleType(typeRefOf(arena, type.inner)));
    if (generatedRenderFunctions.contains(name)) return name;
    IrFunction function{name, {{"value", optional}}, IrTypes::string(), {}};
    function.refParams.add(0);
    generatedRenderFunctions.set(name, function);
    IrExpr value = var("value", optional);
    IrExpr absent = make(arena, IrExprBinary{value, IrBinaryOp::EQ, var("__null", IrTypes::any()), IrTypes::boolean()});
    IrExpr held = make(arena, IrExprNumCast{value, type.inner});
    function.body = {make(arena, IrStmtIf{absent, {make(arena, IrStmtReturn{make(arena, IrExprStringLiteral{"null"})})}, std::nullopt}),
                     make(arena, IrStmtReturn{make(arena, IrExprStringTemplate{{irExprPart(rendered(held))}})})};
    generatedRenderFunctions.set(name, function);
    return name;
}

/** The function that writes an `Array` of [type]'s element type: `[a, b]`. */
std::string IrGenerator::renderArrayFunction(const IrTypeArray& type) {
    IrType unsized = make(arena, IrTypeArray{type.element, std::nullopt});
    std::string name = "__render_" + identifierSafe(MonoNames::mangleType(typeRefOf(arena, unsized)));
    if (generatedRenderFunctions.contains(name)) return name;
    // Registered before its body is built, so an array of arrays reaches it. The array is borrowed.
    IrFunction placeholder{name, {{"values", unsized}}, IrTypes::string(), {}};
    placeholder.refParams.add(0);
    generatedRenderFunctions.set(name, placeholder);
    IrExpr values = var("values", unsized);
    IrExpr out = var("out", IrTypes::string());
    IrExpr index = var("index", IrTypes::intType());
    auto appended = [&](std::vector<IrTemplatePart> parts) -> IrStmt {
        std::vector<IrTemplatePart> all{irExprPart(out)};
        all.insert(all.end(), parts.begin(), parts.end());
        return make(arena, IrStmtAssignment{"out", make(arena, IrExprStringTemplate{std::move(all)})});
    };
    IrExpr one = make(arena, IrExprIntLiteral{1});
    IrExpr zero = make(arena, IrExprIntLiteral{0});
    std::vector<IrStmt> loop{
        make(arena, IrStmtIf{make(arena, IrExprBinary{index, IrBinaryOp::GT, zero, IrTypes::boolean()}), {appended({irLiteralPart(", ")})},
                             std::nullopt}),
        appended({renderedElement(make(arena, IrExprIndex{values, index, type.element}))}),
        make(arena, IrStmtAssignment{"index", make(arena, IrExprBinary{index, IrBinaryOp::ADD, one, IrTypes::intType()})}),
    };
    std::vector<IrStmt> body{
        make(arena, IrStmtVarDecl{"out", IrTypes::string(), make(arena, IrExprStringLiteral{"["})}),
        make(arena, IrStmtVarDecl{"index", IrTypes::intType(), make(arena, IrExprIntLiteral{0})}),
        make(arena, IrStmtWhile{make(arena, IrExprBinary{index, IrBinaryOp::LT, make(arena, IrExprMember{values, "size", IrTypes::intType()}),
                                                         IrTypes::boolean()}),
                                std::move(loop)}),
        make(arena, IrStmtReturn{make(arena, IrExprStringTemplate{{irExprPart(out), irLiteralPart("]")}})}),
    };
    IrFunction function{name, {{"values", unsized}}, IrTypes::string(), std::move(body)};
    function.refParams.add(0);
    generatedRenderFunctions.set(name, function);
    return name;
}

/**
 * `for x in a..b [by s]` over a `Step` type other than `Int`, or `for x in r [by s]`
 * over a `Range<T>` value ([range] none), lowered as the loop it stands for (RANGE_DIP §6).
 */
IrStmt IrGenerator::lowerWalk(const StmtFor& stmt, const ExprRange* range) {
    std::string w = "__walk" + std::to_string(walkCounter++);
    int32_t line = stmt.line;
    TypeRef rowRef = table.lookupRangeBounds(stmt.iterable);
    if (!rowRef) fail("line " + std::to_string(line) + ": this walk was not typed");
    TypeAnnotation strideAnnotation{table.lookupWalkStride(stmt.iterable)};
    TypeAnnotation rowAnnotation{rowRef};
    TypeAnnotation boolAnnotation{namedRef(arena, "Bool")};
    TypeAnnotation longAnnotation{namedRef(arena, "Long")};
    auto id = [&](const std::string& name) -> Expr { return make(arena, ExprIdentifier{name, line}); };
    auto member = [&](const Expr& target, const std::string& name) -> Expr {
        ExprMember m;
        m.target = target;
        m.name = name;
        m.line = line;
        return make(arena, std::move(m));
    };
    auto methodCall = [&](const Expr& target, const std::string& name, std::vector<Expr> args) -> Expr {
        ExprMethodCall m;
        m.target = target;
        m.name = name;
        m.args = std::move(args);
        m.line = line;
        return make(arena, std::move(m));
    };
    auto longLit = [&](int64_t value) -> Expr {
        ExprCast c;
        c.expr = make(arena, ExprIntLiteral{value, line});
        c.targetType = namedRef(arena, "Long");
        c.line = line;
        return make(arena, std::move(c));
    };
    auto boolLit = [&](bool value) -> Expr { return make(arena, ExprBoolLiteral{value, line}); };
    auto binary = [&](const Expr& left, TokenType op, const Expr& right) -> Expr { return make(arena, ExprBinary{left, op, right, line}); };
    // A literal's direction is a constant here, and folds away.
    auto notExpr = [&](const Expr& expr) -> Expr {
        if (const ExprBoolLiteral* b = as<ExprBoolLiteral>(expr)) return boolLit(!b->value);
        return make(arena, ExprUnary{TokenType::BANG, expr, line});
    };
    auto andExpr = [&](const Expr& a, const Expr& b) -> Expr {
        if (const ExprBoolLiteral* x = as<ExprBoolLiteral>(a)) return x->value ? b : a;
        if (const ExprBoolLiteral* y = as<ExprBoolLiteral>(b)) return y->value ? a : b;
        return binary(a, TokenType::AND_AND, b);
    };
    auto pick = [&](const Expr& flag, const Expr& ifSet, const Expr& otherwise) -> Expr {
        if (const ExprBoolLiteral* f = as<ExprBoolLiteral>(flag)) return f->value ? ifSet : otherwise;
        return make(arena, ExprIfExpr{flag, ifSet, otherwise, line});
    };
    auto breakUnless = [&](const Expr& condition) -> Stmt {
        StmtBreak b;
        b.line = line;
        return make(arena, StmtIf{notExpr(condition), {make(arena, std::move(b))}, std::nullopt, line});
    };
    auto fin = [&](const std::string& name, const TypeAnnotation& type, const Expr& init) -> Stmt {
        return make(arena, StmtFinDecl{name, type, init, line});
    };
    auto varDecl = [&](const std::string& name, const TypeAnnotation& type, const Expr& init) -> Stmt {
        return make(arena, StmtVarDecl{name, type, init, line});
    };
    auto assign = [&](const std::string& name, const Expr& value) -> Stmt { return make(arena, StmtAssignment{name, value, line}); };
    std::string start = w + "_start";
    std::string end = w + "_end";
    std::string step = w + "_step";
    std::string first = w + "_first";
    std::string go = w + "_go";
    std::string k = w + "_k";
    std::string previous = w + "_previous";
    std::string current = w + "_row";
    std::vector<Stmt> stmts;
    Expr descending, upperIncluded, lower;
    if (range) {
        stmts.push_back(fin(start, rowAnnotation, range->from));
        stmts.push_back(fin(end, rowAnnotation, range->to));
        descending = boolLit(range->descending);
        // `a>..b` leaves `a` out; `a..b` keeps `b`, `a..<b` does not.
        upperIncluded = boolLit(!range->descending && range->inclusive);
        lower = id(range->descending ? end : start);
    } else {
        std::string held = w + "_range";
        stmts.push_back(fin(held, TypeAnnotation{}, stmt.iterable));
        stmts.push_back(fin(start, rowAnnotation, member(id(held), "start")));
        stmts.push_back(fin(end, rowAnnotation, member(id(held), "end")));
        stmts.push_back(fin(w + "_descending", boolAnnotation, member(id(held), "descending")));
        stmts.push_back(fin(w + "_upperIncluded", boolAnnotation, member(id(held), "upperIncluded")));
        stmts.push_back(fin(w + "_lower", rowAnnotation, member(id(held), "lower")));
        descending = id(w + "_descending");
        upperIncluded = id(w + "_upperIncluded");
        lower = id(w + "_lower");
    }
    std::string stepWord = stmt.step ? stepText(stmt.step) : "unit";
    stmts.push_back(fin(step, strideAnnotation, stmt.step ? stmt.step : member(id(start), "unit")));
    // The step must move forward, checked before any row. A NaN bound is ordered with nothing.
    stmts.push_back(make(
        arena, StmtAssert{binary(binary(notExpr(binary(lower, TokenType::LESS_EQUAL, lower)), TokenType::OR_OR,
                                        notExpr(methodCall(lower, "reaches", {id(step), longLit(1)}))),
                                 TokenType::OR_OR, binary(methodCall(lower, "moved", {id(step), longLit(1)}), TokenType::GREATER, lower)),
                          make(arena, ExprStringLiteral{"the step 'by " + stepWord + "' does not move the range forward", line}), line}));
    stmts.push_back(varDecl(first, rowAnnotation, id(start)));
    stmts.push_back(varDecl(go, boolAnnotation, boolLit(true)));
    // A range that leaves its start out - `a>..b` - begins one unit below it.
    Expr startLeftOut = andExpr(descending, notExpr(upperIncluded));
    const ExprBoolLiteral* leftOutLiteral = as<ExprBoolLiteral>(startLeftOut);
    if (!(leftOutLiteral && !leftOutLiteral->value)) {
        std::string unit = w + "_unit";
        std::vector<Stmt> moveDown{
            fin(unit, strideAnnotation, member(id(start), "unit")),
            assign(go, methodCall(id(start), "reaches", {id(unit), longLit(-1)})),
            make(arena, StmtIf{id(go), {assign(first, methodCall(id(start), "moved", {id(unit), longLit(-1)}))}, std::nullopt, line}),
        };
        if (leftOutLiteral) {
            stmts.insert(stmts.end(), moveDown.begin(), moveDown.end());
        } else {
            stmts.push_back(make(arena, StmtIf{startLeftOut, moveDown, std::nullopt, line}));
        }
    }
    Expr direction;
    if (const ExprBoolLiteral* d = as<ExprBoolLiteral>(descending)) {
        direction = longLit(d->value ? -1 : 1);
    } else {
        stmts.push_back(fin(w + "_direction", longAnnotation, pick(descending, longLit(-1), longLit(1))));
        direction = id(w + "_direction");
    }
    stmts.push_back(varDecl(k, longAnnotation, longLit(-1)));
    stmts.push_back(varDecl(previous, rowAnnotation, id(first)));
    Expr moves = binary(direction, TokenType::STAR, id(k));
    // Descending, the end is the lower bound and always in; ascending, the upper one, in when the range keeps it.
    Expr within = pick(descending, binary(id(current), TokenType::GREATER_EQUAL, id(end)),
                       pick(upperIncluded, binary(id(current), TokenType::LESS_EQUAL, id(end)), binary(id(current), TokenType::LESS, id(end))));
    Expr advanced = pick(descending, binary(id(current), TokenType::LESS, id(previous)), binary(id(current), TokenType::GREATER, id(previous)));
    ExprCall stuck;
    stuck.callee = "__step_stuck_text";
    stuck.args = {id(previous)};
    stuck.line = line;
    std::vector<Stmt> loopBody{
        assign(k, binary(id(k), TokenType::PLUS, longLit(1))),
        breakUnless(methodCall(id(first), "reaches", {id(step), moves})),
        fin(current, rowAnnotation, methodCall(id(first), "moved", {id(step), moves})),
        breakUnless(within),
        // A row that does not move past the one before would be visited forever.
        make(arena, StmtAssert{binary(binary(id(k), TokenType::EQUAL_EQUAL, longLit(0)), TokenType::OR_OR, advanced), make(arena, std::move(stuck)), line}),
        assign(previous, id(current)),
        fin(stmt.name, TypeAnnotation{stmt.declaredType ? stmt.declaredType : rowRef}, id(current)),
    };
    if (stmt.indexName) {
        ExprCast toInt;
        toInt.expr = id(k);
        toInt.targetType = namedRef(arena, "Int");
        toInt.line = line;
        loopBody.push_back(fin(*stmt.indexName, TypeAnnotation{namedRef(arena, "Int")}, make(arena, std::move(toInt))));
    }
    loopBody.insert(loopBody.end(), stmt.body.begin(), stmt.body.end());
    StmtLoop loop;
    loop.body = std::move(loopBody);
    loop.line = line;
    loop.label = stmt.label;
    stmts.push_back(make(arena, StmtIf{id(go), {make(arena, std::move(loop))}, std::nullopt, line}));
    return lowerStmt(make(arena, StmtScope{std::move(stmts), line}));
}

/** What a walk fails with when a type's `offset` hands back a row that is not past [previous]. */
IrExpr IrGenerator::stepStuckText(const Expr& previous) {
    if (std::optional<std::string> param = witnessParamOf(previous)) {
        const IrExpr* descriptor = witnessSources.get(*param);
        if (!descriptor) failWith(FailureKind::NoSuchElement, "Key " + *param + " is missing in the map.");
        IrExpr source = *descriptor;
        return witnessCall("__witness_step_stuck", {source, lowerExpr(previous)}, IrTypes::string());
    }
    IrExpr value = lowerExpr(previous);
    IrType type = typeOf(value);
    std::string typeName = irIs<IrTypeNamed>(type) ? substringAfterLast(irCast<IrTypeNamed>(type).name, "__") : toString(type);
    return lowerExpr(make(arena, ExprStringTemplate{{literalPart("'offset' of '" + typeName + "' did not move past "), exprPart(previous)}, lineOf(previous)}));
}

/** `a..b` as the `Range<T>` value the resolver typed it as: `Range<T>(a, b, upperIncluded, descending)`. */
IrExpr IrGenerator::lowerRangeValue(const ExprRange& expr) {
    TypeRef bounds = table.lookupRangeBounds(Expr(const_cast<ExprRange*>(&expr)));
    if (!bounds) fail("line " + std::to_string(expr.line) + ": this range was not typed as a value");
    auto typed = [&](const Expr& bound) -> Expr {
        bool literal = is<ExprIntLiteral>(bound) || is<ExprDoubleLiteral>(bound);
        if (const ExprUnary* u = as<ExprUnary>(bound); u && u->op == TokenType::MINUS) {
            literal = literal || is<ExprIntLiteral>(u->operand) || is<ExprDoubleLiteral>(u->operand);
        }
        if (!literal) return bound;
        ExprCast c;
        c.expr = bound;
        c.targetType = bounds;
        c.line = lineOf(bound);
        return make(arena, std::move(c));
    };
    bool upperIncluded = !expr.descending && expr.inclusive;
    ExprCall rangeCall;
    rangeCall.callee = Intrinsics::RANGE;
    rangeCall.args = {typed(expr.from), typed(expr.to), make(arena, ExprBoolLiteral{upperIncluded, expr.line}),
                      make(arena, ExprBoolLiteral{expr.descending, expr.line})};
    rangeCall.line = expr.line;
    rangeCall.column = expr.column;
    rangeCall.typeArgs = {bounds};
    return lowerExpr(make(arena, std::move(rangeCall)));
}

/** The generated function writing a `Range<T>` out as it is written, or none for any other type. */
std::optional<std::string> IrGenerator::renderRangeFunction(const IrTypeNamed& type) {
    if (substringAfterLast(type.name, "__") != Intrinsics::RANGE || type.args.size() != 1) return std::nullopt;
    std::optional<std::string> text = table.lookupMethod(type.name, "_text");
    if (!text) return std::nullopt;
    // Named by its element type: a `Range<Char>` and a `Range<String>` quote their bounds differently.
    std::string name = "__render_range_" + identifierSafe(MonoNames::mangleType(typeRefOf(arena, type.args[0])));
    if (generatedRenderFunctions.contains(name)) return name;
    IrType rangeType(const_cast<IrTypeNamed*>(&type));
    IrFunction placeholder{name, {{"range", rangeType}}, IrTypes::string(), {}};
    placeholder.refParams.add(0);
    generatedRenderFunctions.set(name, placeholder);
    table.pushScope();
    pushNameScope();
    struct Restore {
        IrGenerator& self;
        ~Restore() {
            self.popNameScope();
            self.table.popScope();
        }
    } restore{*this};
    std::string param = registerName("__range");
    VariableSymbol v;
    v.name = "__range";
    v.type = rangeType;
    v.mutable_ = false;
    table.defineVariable(v);
    Expr self = make(arena, ExprIdentifier{"__range", 0});
    ExprMember startMember;
    startMember.target = self;
    startMember.name = "start";
    IrExpr startValue = lowerExpr(make(arena, std::move(startMember)));
    ExprMember endMember;
    endMember.target = self;
    endMember.name = "end";
    IrExpr endValue = lowerExpr(make(arena, std::move(endMember)));
    IrExpr textCall = call(*text,
                           {var(param, rangeType), make(arena, IrExprStringTemplate{{renderedElement(startValue)}}),
                            make(arena, IrExprStringTemplate{{renderedElement(endValue)}})},
                           IrTypes::string());
    IrFunction function{name, {{param, rangeType}}, IrTypes::string(), {make(arena, IrStmtReturn{textCall})}};
    function.refParams.add(0);
    generatedRenderFunctions.set(name, function);
    return name;
}

/** Converts an enum value to its source-level qualified spelling, and a caught error to its case's name. */
IrExpr IrGenerator::stringifyEnum(const IrExpr& expr) {
    if (const IrExprVar* v = as<IrExprVar>(expr); v && caughtErrors.contains(v->name)) return make(arena, IrExprEnumToString{expr});
    const IrTypeNamed* n = irAs<IrTypeNamed>(typeOf(expr));
    if (!n || !table.lookupEnum(n->name)) return expr;
    return make(arena, IrExprStringTemplate{{irLiteralPart(n->name + "."), irExprPart(make(arena, IrExprEnumToString{expr}))}});
}

/** Rewrites an expression tree, replacing one value (compared structurally) with another. */
IrExpr IrGenerator::replaceExpr(const IrExpr& expr, const IrExpr& from, const IrExpr& to) {
    if (irExprEquals(expr, from)) return to;
    auto all = [&](const std::vector<IrExpr>& items) {
        std::vector<IrExpr> out;
        for (const IrExpr& e : items) out.push_back(replaceExpr(e, from, to));
        return out;
    };
    switch (expr.kind()) {
        case IrExprKind::Unary: {
            IrExprUnary c = cast<IrExprUnary>(expr);
            c.operand = replaceExpr(c.operand, from, to);
            return make(arena, std::move(c));
        }
        case IrExprKind::IncDec: {
            IrExprIncDec c = cast<IrExprIncDec>(expr);
            c.target = &cast<IrExprVar>(replaceExpr(IrExpr(c.target), from, to));
            return make(arena, std::move(c));
        }
        case IrExprKind::Binary: {
            IrExprBinary c = cast<IrExprBinary>(expr);
            c.left = replaceExpr(c.left, from, to);
            c.right = replaceExpr(c.right, from, to);
            return make(arena, std::move(c));
        }
        case IrExprKind::Call: {
            IrExprCall c = cast<IrExprCall>(expr);
            c.args = all(c.args);
            return make(arena, std::move(c));
        }
        case IrExprKind::ArrayLiteral: {
            IrExprArrayLiteral c = cast<IrExprArrayLiteral>(expr);
            c.elements = all(c.elements);
            return make(arena, std::move(c));
        }
        case IrExprKind::MapLit: {
            IrExprMapLit c = cast<IrExprMapLit>(expr);
            for (auto& [k, v] : c.entries) {
                k = replaceExpr(k, from, to);
                v = replaceExpr(v, from, to);
            }
            return make(arena, std::move(c));
        }
        case IrExprKind::SetLit: {
            IrExprSetLit c = cast<IrExprSetLit>(expr);
            c.elements = all(c.elements);
            return make(arena, std::move(c));
        }
        case IrExprKind::Index: {
            IrExprIndex c = cast<IrExprIndex>(expr);
            c.target = replaceExpr(c.target, from, to);
            c.index = replaceExpr(c.index, from, to);
            return make(arena, std::move(c));
        }
        case IrExprKind::Member: {
            IrExprMember c = cast<IrExprMember>(expr);
            c.target = replaceExpr(c.target, from, to);
            return make(arena, std::move(c));
        }
        case IrExprKind::MethodCall: {
            IrExprMethodCall c = cast<IrExprMethodCall>(expr);
            c.target = replaceExpr(c.target, from, to);
            c.args = all(c.args);
            return make(arena, std::move(c));
        }
        case IrExprKind::StructCtor: {
            IrExprStructCtor c = cast<IrExprStructCtor>(expr);
            c.args = all(c.args);
            return make(arena, std::move(c));
        }
        case IrExprKind::StringTemplate: {
            IrExprStringTemplate c = cast<IrExprStringTemplate>(expr);
            for (IrTemplatePart& p : c.parts) {
                if (!p.isLiteral) p.expr = replaceExpr(p.expr, from, to);
            }
            return make(arena, std::move(c));
        }
        case IrExprKind::TupleLit: {
            IrExprTupleLit c = cast<IrExprTupleLit>(expr);
            c.elements = all(c.elements);
            return make(arena, std::move(c));
        }
        case IrExprKind::VariantLit: {
            IrExprVariantLit c = cast<IrExprVariantLit>(expr);
            c.elements = all(c.elements);
            return make(arena, std::move(c));
        }
        case IrExprKind::TupleAccess: {
            IrExprTupleAccess c = cast<IrExprTupleAccess>(expr);
            c.target = replaceExpr(c.target, from, to);
            return make(arena, std::move(c));
        }
        case IrExprKind::CatchExpr: {
            IrExprCatchExpr c = cast<IrExprCatchExpr>(expr);
            c.expr = replaceExpr(c.expr, from, to);
            c.fallback = replaceExpr(c.fallback, from, to);
            return make(arena, std::move(c));
        }
        case IrExprKind::IfExpr: {
            IrExprIfExpr c = cast<IrExprIfExpr>(expr);
            c.condition = replaceExpr(c.condition, from, to);
            c.thenExpr = replaceExpr(c.thenExpr, from, to);
            c.elseExpr = replaceExpr(c.elseExpr, from, to);
            return make(arena, std::move(c));
        }
        case IrExprKind::NumCast: {
            IrExprNumCast c = cast<IrExprNumCast>(expr);
            c.value = replaceExpr(c.value, from, to);
            return make(arena, std::move(c));
        }
        case IrExprKind::EnumToString: {
            IrExprEnumToString c = cast<IrExprEnumToString>(expr);
            c.value = replaceExpr(c.value, from, to);
            return make(arena, std::move(c));
        }
        case IrExprKind::Await: {
            IrExprAwait c = cast<IrExprAwait>(expr);
            c.value = replaceExpr(c.value, from, to);
            return make(arena, std::move(c));
        }
        case IrExprKind::Spread: {
            IrExprSpread c = cast<IrExprSpread>(expr);
            c.array = replaceExpr(c.array, from, to);
            return make(arena, std::move(c));
        }
        default:
            return expr;
    }
}

/** Collects free runtime values captured by a lifted trace body. */
void IrGenerator::collectTraceCaptures(const IrExpr& expr, OrderedMap<std::string, IrType>& captures) {
    auto ex = [&](const IrExpr& e) { collectTraceCaptures(e, captures); };
    auto all = [&](const std::vector<IrExpr>& items) {
        for (const IrExpr& e : items) ex(e);
    };
    switch (expr.kind()) {
        case IrExprKind::Var: {
            const IrExprVar& v = cast<IrExprVar>(expr);
            if (!captures.contains(v.name)) captures.set(v.name, v.type);
            break;
        }
        case IrExprKind::Unary: ex(cast<IrExprUnary>(expr).operand); break;
        case IrExprKind::IncDec: ex(IrExpr(cast<IrExprIncDec>(expr).target)); break;
        case IrExprKind::Binary:
            ex(cast<IrExprBinary>(expr).left);
            ex(cast<IrExprBinary>(expr).right);
            break;
        case IrExprKind::Call: all(cast<IrExprCall>(expr).args); break;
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
            for (const IrTemplatePart& p : cast<IrExprStringTemplate>(expr).parts) {
                if (!p.isLiteral) ex(p.expr);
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
        case IrExprKind::Await: ex(cast<IrExprAwait>(expr).value); break;
        case IrExprKind::Spread: ex(cast<IrExprSpread>(expr).array); break;
        default:
            break;
    }
}

/** Lifts a trace body into a named function and leaves a typed call at the trace site. */
IrStmt IrGenerator::liftTrace(const IrExpr& level, const IrExpr& displayLevel, const IrExpr& message, const std::vector<std::string>& variants) {
    std::string owner = currentTraceOwner ? *currentTraceOwner : "module";
    int32_t index = traceLambdaIndices.getOrPut(owner, 0);
    traceLambdaIndices.set(owner, index + 1);
    std::string functionName = "__" + owner + "_lambda" + std::to_string(index);
    IrExpr levelParam = var("level", named("LogLevel"));

    IrExpr bodyExpr = replaceExpr(message, level, levelParam);
    if (!irIs<IrTypeString>(typeOf(bodyExpr))) bodyExpr = make(arena, IrExprStringTemplate{{irExprPart(stringifyEnum(bodyExpr))}});

    OrderedMap<std::string, IrType> captures;
    collectTraceCaptures(bodyExpr, captures);
    std::vector<IrParam> captureParams;
    std::vector<IrExpr> captureArgs;
    for (const auto& [name, type] : captures) {
        if (name == "level") continue;
        std::string paramName = "__capture_" + name;
        bodyExpr = replaceExpr(bodyExpr, var(name, type), var(paramName, type));
        captureParams.emplace_back(paramName, type);
        captureArgs.push_back(var(name, type));
    }

    // The captured values are only read to format the message: borrowed.
    std::vector<IrParam> params{{"level", named("LogLevel")}};
    params.insert(params.end(), captureParams.begin(), captureParams.end());
    IrFunction function{functionName, params, IrTypes::string(), {make(arena, IrStmtReturn{bodyExpr})}};
    for (size_t i = 1; i <= captureParams.size(); i++) function.refParams.add((int32_t)i);
    generatedTraceFunctions.push_back(std::move(function));
    std::vector<IrExpr> args{level};
    args.insert(args.end(), captureArgs.begin(), captureArgs.end());
    IrExpr traceCall = call(functionName, args, IrTypes::string());
    return make(arena, IrStmtTrace{level, traceCall, variants, false, true, displayLevel});
}

}  // namespace azora
