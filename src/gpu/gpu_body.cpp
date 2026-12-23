// GPU function bodies and global constants in one shader dialect (see gpu_body.h).
#include "gpu/gpu_body.h"

#include "base/failure.h"
#include "base/numbers.h"
#include "base/text.h"
#include "gpu/gpu_intrinsics.h"
#include "semantic/slot_patterns.h"

#include <algorithm>
#include <cmath>
#include <set>

namespace azora {

namespace {

GpuValue gpuValue(GpuType type, std::string code, bool writable = false, std::optional<GpuResource> resource = std::nullopt) {
    GpuValue value;
    value.type = std::move(type);
    value.code = std::move(code);
    value.writable = writable;
    value.resource = resource;
    return value;
}

bool comparableScalar(const GpuType& type) {
    return type == gpuInt() || type == gpuUInt() || type == gpuBool() || type == gpuFloat();
}

bool integerScalar(GpuScalar scalar) { return scalar == GpuScalar::INT || scalar == GpuScalar::UINT; }

bool arithmeticScalar(GpuScalar scalar) { return integerScalar(scalar) || scalar == GpuScalar::FLOAT; }

bool integerOperator(TokenType op) {
    switch (op) {
        case TokenType::PERCENT:
        case TokenType::AMP:
        case TokenType::PIPE:
        case TokenType::CARET:
        case TokenType::SHIFT_LEFT:
        case TokenType::SHIFT_RIGHT:
        case TokenType::SHIFT_RIGHT_UNSIGNED: return true;
        default: return false;
    }
}

bool arithmeticOperator(TokenType op) {
    return integerOperator(op) || op == TokenType::PLUS || op == TokenType::MINUS || op == TokenType::STAR || op == TokenType::SLASH;
}

/** The operator's spelling in shader code, or nullptr when it has none. */
const char* binaryOperator(TokenType op) {
    switch (op) {
        case TokenType::PLUS: return "+";
        case TokenType::MINUS: return "-";
        case TokenType::STAR: return "*";
        case TokenType::SLASH: return "/";
        case TokenType::PERCENT: return "%";
        case TokenType::AMP: return "&";
        case TokenType::PIPE: return "|";
        case TokenType::CARET: return "^";
        case TokenType::SHIFT_LEFT: return "<<";
        case TokenType::SHIFT_RIGHT:
        // Shader code has the one `>>`, which fills by its left side's sign: see render().
        case TokenType::SHIFT_RIGHT_UNSIGNED: return ">>";
        case TokenType::AND_AND: return "&&";
        case TokenType::OR_OR: return "||";
        case TokenType::EQUAL_EQUAL: return "==";
        case TokenType::BANG_EQUAL: return "!=";
        case TokenType::LESS: return "<";
        case TokenType::LESS_EQUAL: return "<=";
        case TokenType::GREATER: return ">";
        case TokenType::GREATER_EQUAL: return ">=";
        default: return nullptr;
    }
}

/** The operator as messages spell it ("null" when it has no shader spelling). */
std::string operatorText(TokenType op) {
    const char* spelling = binaryOperator(op);
    return spelling ? spelling : "null";
}

/** The operator's shader spelling; a missing one fails as a missing map key does. */
std::string requireOperator(TokenType op) {
    const char* spelling = binaryOperator(op);
    if (!spelling) failWith(FailureKind::NoSuchElement, std::string("Key ") + tokenTypeName(op) + " is missing in the map.");
    return spelling;
}

std::string typeText(const std::optional<GpuType>& type) { return type ? type->text() : "null"; }

const GpuType* numericOf(const GpuType& type) { return type.is(GpuType::Kind::Numeric) ? &type : nullptr; }

/** An integer literal, negated or not: it takes its type from the other operand. */
bool literal(const Expr& expr) {
    if (is<ExprIntLiteral>(expr)) return true;
    const ExprUnary* unary = as<ExprUnary>(expr);
    return unary && unary->op == TokenType::MINUS && is<ExprIntLiteral>(unary->operand);
}

/** Some floats print in exponent form ("1.0E-6"): every target reads that with an 'f'. */
std::string floatSpelling(float value) {
    std::string text = floatText(value);
    bool decimal = contains(text, '.') || contains(text, 'E') || contains(text, 'e');
    return (decimal ? text : text + ".0") + "f";
}

GpuType scalarComponent(const GpuType& type) {
    if (type.is(GpuType::Kind::Numeric)) return GpuType::numeric(type.scalar);
    if (type.is(GpuType::Kind::Matrix)) return gpuFloat();
    return type;
}

bool constantElement(const GpuType& type) {
    return type.is(GpuType::Kind::Matrix) || (type.is(GpuType::Kind::Numeric) && type != gpuUnit());
}

std::optional<GpuType> inferredLiteral(const Expr& expr) {
    if (is<ExprDoubleLiteral>(expr)) return gpuFloat();
    if (const ExprUnary* unary = as<ExprUnary>(expr)) {
        if (is<ExprDoubleLiteral>(unary->operand)) return gpuFloat();
    }
    return std::nullopt;
}

std::string describe(GpuResource resource) {
    switch (resource) {
        case GpuResource::STORAGE: return "a writable buffer";
        case GpuResource::READ_STORAGE: return "a buffer";
        case GpuResource::CONSTANT: return "a @Constant buffer";
        case GpuResource::UNIFORM: return "a uniform block";
        case GpuResource::TEXTURE: return "a texture";
        case GpuResource::SAMPLER: return "a sampler";
        case GpuResource::WORKGROUP: return "a workgroup array";
    }
    AZORA_UNREACHABLE();
}

/** A node kind's simple name: `Throw` for `Stmt.Throw`. */
std::string simpleName(const char* dumpName) { return substringAfterLast(dumpName, "."); }

}  // namespace

GpuBody::GpuBody(GpuEmitter& emitter, const GpuFunction* function, std::string file, std::vector<std::optional<GpuValue>> resources,
                 std::string symbol)
    : emitter(emitter),
      function(function),
      file(std::move(file)),
      resources(std::move(resources)),
      symbol(std::move(symbol)),
      program(emitter.program),
      target(emitter.target),
      scopes(1) {}

std::string GpuBody::emit() {
    if (function == nullptr) fail("Required value was null.");
    const GpuFunction& fn = *function;
    if (fn.receiver()) bind(fn.decl.receiverName, gpuValue(fn.owner->type(), "az_self", fn.mutableReceiver()), fn.site());
    for (size_t index = 0; index < fn.parameters.size(); index++) {
        const GpuParameter& parameter = fn.parameters[index];
        std::optional<GpuResource> resource = parameter.resource();
        GpuValue value;
        if (!resource) {
            value = gpuValue(parameter.type, emitter.parameter(index));
        } else if (target == GpuTarget::METAL) {
            value = gpuValue(parameter.type, emitter.parameter(index), *resource == GpuResource::STORAGE || *resource == GpuResource::WORKGROUP,
                             resource);
        } else if (index < resources.size() && resources[index]) {
            value = *resources[index];
        } else {
            fn.site().fail("internal: unbound GPU resource '" + parameter.name + "'");
        }
        bind(parameter.name, value, fn.site());
    }
    line(emitter.signature(fn, symbol) + " {");
    indentation++;
    bool alwaysReturns = statements(fn.decl.body);
    fn.site().require(fn.result == gpuUnit() || alwaysReturns, "'" + fn.displayName() + "' must return " + fn.result.text() + " on every path");
    indentation--;
    line("}");
    return code;
}

GpuValue GpuBody::constant(const Expr& expression, const std::optional<GpuType>& expected) {
    GpuSite site = this->site(expression);
    if (const ExprArrayLiteral* listed = as<ExprArrayLiteral>(expression)) {
        const GpuType* array = expected && expected->is(GpuType::Kind::FixedArray) ? &*expected : nullptr;
        site.require(!listed->elements.empty(), "a constant array lists its values");
        std::vector<GpuValue> values;
        for (const Expr& element : listed->elements) {
            values.push_back(this->expression(element, array ? std::optional<GpuType>(*array->element) : inferredLiteral(element)));
        }
        GpuType type = GpuType::fixedArray(values.front().type, (int32_t)values.size());
        site.require(array == nullptr || *array == type, "expected " + (array ? array->text() : std::string("null")) + ", got " + type.text());
        bool uniform = std::all_of(values.begin(), values.end(), [&](const GpuValue& value) { return value.type == *type.element; });
        site.require(uniform && constantElement(*type.element), "a constant array holds numbers, vectors or matrices of one type");
        std::vector<std::string> codes;
        for (const GpuValue& value : values) codes.push_back(value.code);
        return gpuValue(type, emitter.arrayLiteral(type, codes));
    }
    GpuValue value = this->expression(expression, expected);
    site.require(constantElement(value.type), "global fin needs a numeric, Bool or matrix constant");
    return value;
}

void GpuBody::line(const std::string& text) {
    code += repeat("    ", indentation);
    code += text;
    code += '\n';
}

template <class Body>
bool GpuBody::block(const std::string& header, Body body) {
    line(header + " {");
    indentation++;
    scopes.emplace_back();
    bool returns = body();
    scopes.pop_back();
    indentation--;
    line("}");
    return returns;
}

std::string GpuBody::temporary() { return "az_l_" + std::to_string(localId++); }

std::optional<GpuValue> GpuBody::lookup(const std::string& name) const {
    for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope) {
        auto found = scope->find(name);
        if (found != scope->end()) return found->second;
    }
    if (const GpuValue* constant = emitter.constants.get(name)) return *constant;
    return std::nullopt;
}

void GpuBody::bind(const std::string& name, const GpuValue& value, const GpuSite& site) {
    std::map<std::string, GpuValue>& scope = scopes.back();
    site.require(scope.count(name) == 0, "duplicate local '" + name + "'");
    scope.insert_or_assign(name, value);
}

GpuValue GpuBody::declare(const std::string& name, const GpuValue& initializer, bool mutable_, const GpuSite& site) {
    site.require(initializer.type != gpuUnit(), "'" + name + "' cannot hold Unit");
    site.require(!initializer.resource || *initializer.resource == GpuResource::UNIFORM,
                 "'" + name + "' cannot hold a " + initializer.type.text() + " resource: use it where it is");
    site.require(program.valueType(initializer.type), "'" + name + "' cannot hold " + initializer.type.text());
    GpuValue local = gpuValue(initializer.type, temporary(), mutable_);
    line(emitter.declaration(local.type, local.code) + " = " + initializer.code + ";");
    bind(name, local, site);
    return local;
}

bool GpuBody::statements(const std::vector<Stmt>& list) {
    bool returns = false;
    for (const Stmt& statement : list) {
        site(statement).require(!returns, "unreachable GPU statement");
        returns = this->statement(statement);
    }
    return returns;
}

GpuValue GpuBody::initializer(const Expr& expr, const std::optional<GpuType>& type, const GpuSite& site) {
    const GpuType* array = type && type->is(GpuType::Kind::FixedArray) ? &*type : nullptr;
    if (const ExprArrayLiteral* listed = as<ExprArrayLiteral>(expr)) {
        site.require(array != nullptr, "an array literal needs a declared Array<Element, Size> type");
        std::vector<std::string> elements;
        if (listed->elements.empty()) {
            site.require(array->size <= 256, "[] fills up to 256 values with zero; larger arrays belong in workgroup or storage memory");
            for (int32_t i = 0; i < array->size; i++) elements.push_back(emitter.zero(*array->element));
        } else {
            site.require((int64_t)listed->elements.size() == array->size,
                         "expected " + std::to_string(array->size) + " values, got " + std::to_string(listed->elements.size()));
            for (const Expr& element : listed->elements) elements.push_back(expression(element, *array->element).code);
        }
        return gpuValue(*array, emitter.arrayLiteral(*array, elements));
    }
    return expression(expr, type);
}

bool GpuBody::statement(const Stmt& stmt) {
    GpuSite site = this->site(stmt);
    switch (stmt.kind()) {
        case StmtKind::VarDecl: {
            const StmtVarDecl& decl = cast<StmtVarDecl>(stmt);
            site.require(decl.valueMutable && !decl.lazy, "only plain var is available on the GPU");
            std::optional<GpuType> type = annotation(decl.type, site);
            GpuValue value = initializer(decl.initializer, type, site);
            declare(decl.name, value, true, site);
            break;
        }
        case StmtKind::FinDecl: {
            const StmtFinDecl& decl = cast<StmtFinDecl>(stmt);
            site.require(!decl.lazy && !decl.synthesized, "only plain fin is available on the GPU");
            std::optional<GpuType> type = annotation(decl.type, site);
            GpuValue value = initializer(decl.initializer, type, site);
            declare(decl.name, value, false, site);
            break;
        }
        case StmtKind::Assignment: {
            const StmtAssignment& assignment = cast<StmtAssignment>(stmt);
            assign(make(program.arena, ExprIdentifier{assignment.name, assignment.line}), assignment.value, assignment.compoundOp, site);
            break;
        }
        case StmtKind::MemberAssign: {
            const StmtMemberAssign& assignment = cast<StmtMemberAssign>(stmt);
            site.require(!assignment.nameExpr, "computed member names are unavailable on the GPU");
            assign(make(program.arena, ExprMember{assignment.target, assignment.name, assignment.line}), assignment.value, assignment.compoundOp,
                   site);
            break;
        }
        case StmtKind::IndexAssign: {
            const StmtIndexAssign& assignment = cast<StmtIndexAssign>(stmt);
            assign(make(program.arena, ExprIndex{assignment.target, assignment.index, assignment.line}), assignment.value, assignment.compoundOp,
                   site);
            break;
        }
        case StmtKind::Return: {
            const StmtReturn& ret = cast<StmtReturn>(stmt);
            if (function == nullptr) failWith(FailureKind::NullPointer, "null");
            const GpuType& result = function->result;
            if (!ret.value) {
                site.require(result == gpuUnit(), "return requires a " + result.text() + " value");
                line("return;");
            } else {
                site.require(result != gpuUnit(), "Unit functions use return without a value");
                GpuValue value = expression(ret.value, result);
                line("return " + value.code + ";");
            }
            return true;
        }
        case StmtKind::ExprStmt: {
            const StmtExprStmt& statement = cast<StmtExprStmt>(stmt);
            GpuValue value = expression(statement.expr, std::nullopt, true);
            // A value expression used for its effects still needs valid statement syntax.
            if (value.type == gpuUnit() || is<ExprIncDec>(statement.expr)) {
                line(value.code + ";");
            } else {
                std::string local = temporary();
                line(emitter.declaration(value.type, local) + " = " + value.code + ";");
            }
            break;
        }
        case StmtKind::If: {
            const StmtIf& branch = cast<StmtIf>(stmt);
            std::string header = "if " + condition(branch.condition);
            bool thenReturns = block(header, [&] { return statements(branch.thenBranch); });
            bool elseReturns = branch.elseBranch ? block("else", [&] { return statements(*branch.elseBranch); }) : false;
            return thenReturns && elseReturns;
        }
        case StmtKind::When: return match(cast<StmtWhen>(stmt));
        case StmtKind::While: {
            const StmtWhile& loopStmt = cast<StmtWhile>(stmt);
            site.require(!loopStmt.label, "labelled loops are unavailable on the GPU");
            loop("while " + condition(loopStmt.condition), loopStmt.body);
            break;
        }
        case StmtKind::For: forRange(cast<StmtFor>(stmt), site); break;
        case StmtKind::Break:
            site.require(loops > 0 && !cast<StmtBreak>(stmt).label, "break requires an enclosing GPU loop");
            line("break;");
            break;
        case StmtKind::Continue:
            site.require(loops > 0 && !cast<StmtContinue>(stmt).label, "continue requires an enclosing GPU loop");
            line("continue;");
            break;
        default: site.fail(simpleName(kindName(stmt.kind())) + " is unavailable on the GPU");
    }
    return false;
}

std::string GpuBody::condition(const Expr& expr) {
    std::string value = expression(expr, gpuBool()).code;
    return startsWith(value, "(") && endsWith(value, ")") ? value : "(" + value + ")";
}

void GpuBody::loop(const std::string& header, const std::vector<Stmt>& body) {
    loops++;
    block(header, [&] { return statements(body); });
    loops--;
}

void GpuBody::forRange(const StmtFor& stmt, const GpuSite& site) {
    const ExprRange* range = as<ExprRange>(stmt.iterable);
    if (range == nullptr) site.fail("GPU for loops require an integer range");
    site.require(!stmt.label && !stmt.indexName && !stmt.step && !range->descending,
                 "GPU for loops use an ascending, unlabelled range with a unit step");
    std::optional<GpuType> declared;
    if (stmt.declaredType) declared = program.type(stmt.declaredType, site);
    GpuValue start = expression(range->from, declared);
    site.require(start.type == gpuInt() || start.type == gpuUInt(), "GPU ranges require Int or UInt bounds");
    GpuValue end = expression(range->to, start.type);
    block("", [&] {
        std::string count = temporary();
        std::string limit = temporary();
        std::string type = emitter.type(start.type);
        line(type + " " + count + " = " + start.code + ";");
        line(type + " " + limit + " = " + end.code + ";");
        std::string advance;
        if (range->inclusive) {
            // Stop at the upper bound even when it is the largest integer of its type.
            std::string more = temporary();
            line("bool " + more + " = true;");
            advance = more + " && " + count + " <= " + limit + "; " + more + " = (" + count + " != " + limit + "), " + count + " += " + type + "(" +
                      more + ")";
        } else {
            advance = count + " < " + limit + "; ++" + count;
        }
        loops++;
        block("for (; " + advance + ")", [&] {
            bind(stmt.name, gpuValue(start.type, count), site);
            return statements(stmt.body);
        });
        loops--;
        return false;
    });
}

bool GpuBody::match(const StmtWhen& stmt) {
    GpuSite site{file, stmt.line};
    GpuValue subject = expression(stmt.scrutinee);
    const GpuAggregate* aggregate = subject.type.is(GpuType::Kind::Named) ? &program.aggregate(subject.type.name) : nullptr;
    const GpuAggregate* enumeration = aggregate && !aggregate->cases.empty() ? aggregate : nullptr;
    site.require(enumeration != nullptr || comparableScalar(subject.type), "when requires a scalar or enum subject");
    std::set<std::string> seen;
    std::string saved = temporary();
    return block("", [&] {
        line(emitter.type(subject.type) + " " + saved + " = " + subject.code + ";");
        bool allReturn = true;
        for (size_t index = 0; index < stmt.branches.size(); index++) {
            const WhenBranch& branch = stmt.branches[index];
            GpuSite branchSite{file, branch.line};
            std::vector<std::pair<std::string, GpuValue>> bindings;
            std::vector<std::string> tests;
            for (const Expr& pattern : branch.patterns) {
                if (enumeration == nullptr) {
                    GpuValue value = expression(pattern, subject.type);
                    tests.push_back(saved + " == " + value.code);
                    continue;
                }
                auto [matched, payload] = enumPattern(*enumeration, pattern);
                branchSite.require(seen.insert(matched->name).second, "duplicate when case '" + matched->name + "'");
                if (!payload.empty()) {
                    branchSite.require(branch.patterns.size() == 1, "payload bindings require their own when branch");
                    for (size_t position = 0; position < payload.size(); position++) {
                        const ExprIdentifier* binding = as<ExprIdentifier>(payload[position]);
                        if (binding == nullptr) this->site(payload[position]).fail("a payload pattern binds a name or _");
                        if (binding->name != "_") {
                            bindings.push_back({binding->name, gpuValue(matched->payload.at(position), saved + "." + matched->field(position))});
                        }
                    }
                }
                std::string tag = enumeration->tagged ? saved + ".az_tag" : saved;
                tests.push_back(tag + " == " + std::to_string(matched->index) + "u");
            }
            std::string test = join(tests, " || ");
            bool exhausted = enumeration != nullptr && seen.size() == enumeration->cases.size();
            branchSite.require(!exhausted || index + 1 == stmt.branches.size(), "unreachable when branch");
            branchSite.require(!exhausted || !stmt.elseBranch, "unreachable when else branch");
            std::string header;
            if (exhausted && index == 0) header = "";
            else if (exhausted) header = "else";
            else if (index == 0) header = "if (" + test + ")";
            else header = "else if (" + test + ")";
            bool returns = block(header, [&] {
                for (const auto& [name, value] : bindings) declare(name, value, false, branchSite);
                return statements(branch.body);
            });
            allReturn = allReturn && returns;
        }
        if (stmt.elseBranch) {
            bool returns = block(stmt.branches.empty() ? "" : "else", [&] { return statements(*stmt.elseBranch); });
            return allReturn && returns;
        }
        return allReturn && enumeration != nullptr && seen.size() == enumeration->cases.size();
    });
}

std::pair<const GpuCase*, std::vector<Expr>> GpuBody::enumPattern(const GpuAggregate& aggregate, const Expr& pattern) {
    GpuSite site = this->site(pattern);
    std::optional<std::pair<const GpuAggregate*, std::string>> qualified;
    if (const ExprIdentifier* identifier = as<ExprIdentifier>(pattern)) {
        qualified = qualifiedMember(identifier->name);
    } else if (const ExprCall* call = as<ExprCall>(pattern)) {
        std::optional<std::pair<const GpuAggregate*, std::string>> member = qualifiedMember(call->callee);
        if (call->typeArgs.empty()) qualified = member;
    }
    std::optional<SlotPatterns::Parts> payload = SlotPatterns::parts(pattern, aggregate.name);
    if (!payload && qualified) {
        std::vector<Expr> args;
        if (const ExprCall* call = as<ExprCall>(pattern)) args = call->args;
        payload = SlotPatterns::Parts{qualified->first->name, qualified->second, args};
    }
    std::string name;
    const ExprMember* member = as<ExprMember>(pattern);
    const ExprIdentifier* owner = member ? as<ExprIdentifier>(member->target) : nullptr;
    if (payload) {
        site.require(payload->slot == aggregate.name, "expected a " + aggregate.name + " case");
        name = payload->variant;
    } else if (const ExprInferredMember* inferred = as<ExprInferredMember>(pattern)) {
        name = inferred->name;
    } else if (owner && owner->name == aggregate.name) {
        name = member->name;
    } else {
        site.fail("expected a " + aggregate.name + " case");
    }
    const GpuCase& matched = findCase(aggregate, name, site);
    std::vector<Expr> bindings = payload ? payload->bindings : std::vector<Expr>{};
    if (payload && !is<ExprIdentifier>(pattern)) {
        site.require(bindings.size() == matched.payload.size(),
                     "'" + name + "' has " + std::to_string(matched.payload.size()) + " payload field(s)");
    }
    return {&matched, bindings};
}

void GpuBody::assign(const Expr& target, const Expr& expr, const std::optional<TokenType>& compound, const GpuSite& site) {
    GpuValue left = expression(target);
    site.require(left.writable, "assignment requires a writable var, field or storage element");
    site.require(!left.type.is(GpuType::Kind::FixedArray) && !left.type.is(GpuType::Kind::Atomic),
                 "arrays are assigned element by element; atomics through atomicStore");
    GpuValue right;
    if (!compound) {
        right = expression(expr, left.type);
    } else {
        // The parser keeps both the original right-hand side and its read/modify/write form.
        const ExprBinary* binary = as<ExprBinary>(expr);
        if (binary == nullptr) site.fail("unsupported compound assignment");
        std::optional<GpuType> wanted;
        if (is<ExprIntLiteral>(binary->right) || is<ExprDoubleLiteral>(binary->right)) wanted = scalarComponent(left.type);
        GpuValue value = expression(binary->right, wanted);
        GpuType combined = checkBinary(*compound, left.type, value.type, site);
        site.require(combined == left.type,
                     "operator " + operatorText(*compound) + "= would change " + left.type.text() + " into " + combined.text());
        if (left.type.is(GpuType::Kind::Matrix) && *compound == TokenType::STAR && value.type.is(GpuType::Kind::Matrix)) {
            line(left.code + " = " + multiply(left, value) + ";");
            return;
        }
        right = value;
    }
    std::string op = compound ? requireOperator(*compound) + "=" : "=";
    line(left.code + " " + op + " " + right.code + ";");
}

std::optional<GpuType> GpuBody::annotation(const TypeAnnotation& annotation, const GpuSite& site) const {
    if (!annotation.isExplicit()) return std::nullopt;
    return program.type(annotation.ref, site);
}

GpuValue GpuBody::expression(const Expr& expr, const std::optional<GpuType>& expected, bool effectAllowed, bool resource) {
    GpuSite site = this->site(expr);
    GpuValue value;
    switch (expr.kind()) {
        case ExprKind::IntLiteral: value = integer(cast<ExprIntLiteral>(expr), expected, site); break;
        case ExprKind::DoubleLiteral: value = floating(cast<ExprDoubleLiteral>(expr), site); break;
        case ExprKind::BoolLiteral: value = gpuValue(gpuBool(), str(cast<ExprBoolLiteral>(expr).value)); break;
        case ExprKind::Identifier: {
            const ExprIdentifier& identifier = cast<ExprIdentifier>(expr);
            if (std::optional<GpuValue> found = lookup(identifier.name)) {
                value = *found;
            } else if (auto qualified = qualifiedMember(identifier.name)) {
                value = makeCase(*qualified->first, qualified->second, {}, site);
            } else {
                site.fail("unknown GPU value '" + identifier.name + "'");
            }
            break;
        }
        case ExprKind::Grouping: {
            value = expression(cast<ExprGrouping>(expr).expr, expected, effectAllowed);
            value.code = "(" + value.code + ")";
            break;
        }
        case ExprKind::Binary: value = binary(cast<ExprBinary>(expr), expected, site); break;
        case ExprKind::Unary: value = unary(cast<ExprUnary>(expr), expected, site); break;
        case ExprKind::IncDec:
            site.require(effectAllowed, "increment and decrement are GPU statements");
            value = increment(cast<ExprIncDec>(expr), site);
            break;
        case ExprKind::Member: value = member(cast<ExprMember>(expr), site); break;
        case ExprKind::InferredMember: {
            const ExprInferredMember& inferred = cast<ExprInferredMember>(expr);
            std::vector<Expr> args = inferred.ctorArgs ? *inferred.ctorArgs : std::vector<Expr>{};
            const GpuAggregate* aggregate = nullptr;
            if (expected && expected->is(GpuType::Kind::Named)) aggregate = &program.aggregate(expected->name);
            else if (inferred.name.empty() && expected) return construct(*expected, args, site);
            if (aggregate == nullptr) site.fail("implicit case needs a known enum type");
            if (inferred.name.empty()) value = construct(aggregate->type(), args, site);
            else value = makeCase(*aggregate, inferred.name, args, site);
            break;
        }
        case ExprKind::Index: value = index(cast<ExprIndex>(expr), site); break;
        case ExprKind::Call: {
            const ExprCall& call = cast<ExprCall>(expr);
            site.require(!call.receiver && call.typeArgs.empty(), "GPU calls require a named non-generic function");
            if (std::optional<GpuType> type = program.findType(call.callee)) {
                value = construct(*type, call.args, site);
            } else if (auto qualified = qualifiedMember(call.callee)) {
                value = staticCall(*qualified->first, qualified->second, call.args, site);
            } else if (const std::shared_ptr<GpuFunction>* callee = program.functions.get(call.callee)) {
                value = this->call(**callee, std::nullopt, call.args, site);
            } else if (gpuIntrinsicNames().contains(call.callee)) {
                value = intrinsic(call.callee, call.args, expected, effectAllowed, site);
            } else {
                site.fail("unknown GPU function '" + call.callee + "'");
            }
            break;
        }
        case ExprKind::MethodCall: value = method(cast<ExprMethodCall>(expr), site, effectAllowed); break;
        case ExprKind::Cast: {
            const ExprCast& castExpr = cast<ExprCast>(expr);
            site.require(castExpr.kind == CastKind::STATIC, "only static numeric casts are available on the GPU");
            GpuType type = program.type(castExpr.targetType, site);
            value = construct(type, {castExpr.expr}, site);
            break;
        }
        case ExprKind::IfExpr: {
            const ExprIfExpr& choice = cast<ExprIfExpr>(expr);
            GpuValue condition = expression(choice.condition, gpuBool());
            GpuValue yes = expression(choice.thenExpr, expected);
            site.require((yes.type.is(GpuType::Kind::Numeric) && yes.type != gpuUnit()) || yes.type.is(GpuType::Kind::Matrix),
                         "conditional values require a scalar, vector or matrix");
            GpuValue no = expression(choice.elseExpr, yes.type);
            value = gpuValue(yes.type, "(" + condition.code + " ? " + yes.code + " : " + no.code + ")");
            break;
        }
        default: site.fail(simpleName(kindName(expr.kind())) + " is unavailable in a GPU expression");
    }
    if (!resource) {
        std::string message;
        switch (value.resource.value_or(GpuResource::UNIFORM)) {
            case GpuResource::STORAGE:
            case GpuResource::READ_STORAGE:
            case GpuResource::CONSTANT:
            case GpuResource::WORKGROUP: message = "a buffer or workgroup array must be indexed to read an element"; break;
            default: message = "a " + value.type.text() + " is used through its methods or passed on";
        }
        site.require(!value.resource || *value.resource == GpuResource::UNIFORM, message);
    }
    site.require(!expected || *expected == value.type, "expected " + typeText(expected) + ", got " + value.type.text());
    return value;
}

GpuValue GpuBody::integer(const ExprIntLiteral& expr, const std::optional<GpuType>& expected, const GpuSite& site, bool negated) {
    site.require(!expr.magnitude, "integer literal is outside the GPU range");
    int64_t number = negated ? -expr.value : expr.value;
    if (expected && *expected == gpuFloat()) return gpuValue(gpuFloat(), floatSpelling((float)number));
    if (expected && *expected == gpuUInt()) {
        site.require(number >= 0 && number <= (int64_t)UINT32_MAX, "UInt literal is outside the GPU range");
        return gpuValue(gpuUInt(), std::to_string(number) + "u");
    }
    site.require(number >= INT32_MIN && number <= INT32_MAX, "Int literal is outside the GPU range");
    // The positive magnitude of the smallest Int does not fit a signed token.
    std::string spelling = number == INT32_MIN ? "(-2147483647 - 1)" : std::to_string(number);
    return gpuValue(gpuInt(), spelling);
}

GpuValue GpuBody::floating(const ExprDoubleLiteral& expr, const GpuSite& site) {
    float value = (float)expr.value;
    site.require(std::isfinite(value) && (expr.value == 0.0 || value != 0.0f), "Float literal is outside the GPU range");
    return gpuValue(gpuFloat(), floatSpelling(value));
}

GpuValue GpuBody::unary(const ExprUnary& expr, const std::optional<GpuType>& expected, const GpuSite& site) {
    if (expr.op == TokenType::MINUS) {
        if (const ExprIntLiteral* number = as<ExprIntLiteral>(expr.operand)) return integer(*number, expected, site, true);
    }
    GpuValue operand = expression(expr.operand, expr.op == TokenType::BANG ? std::nullopt : expected);
    const GpuType* numeric = numericOf(operand.type);
    switch (expr.op) {
        case TokenType::BANG:
            site.require(numeric && numeric->scalar == GpuScalar::BOOL, "! requires Bool");
            if (numeric->width > 1 && target == GpuTarget::VULKAN) return gpuValue(operand.type, "not(" + operand.code + ")");
            return gpuValue(operand.type, "(!" + operand.code + ")");
        case TokenType::PLUS:
            site.require((numeric && numeric->scalar != GpuScalar::BOOL) || operand.type.is(GpuType::Kind::Matrix),
                         "unary + needs number components");
            return operand;
        case TokenType::MINUS:
            site.require((numeric && (numeric->scalar == GpuScalar::INT || numeric->scalar == GpuScalar::FLOAT)) ||
                             operand.type.is(GpuType::Kind::Matrix),
                         "unary - needs Int or Float components");
            return gpuValue(operand.type, "(-" + operand.code + ")");
        case TokenType::TILDE:
            site.require(numeric && integerScalar(numeric->scalar), "~ requires integer components");
            return gpuValue(operand.type, "(~" + operand.code + ")");
        default: site.fail("unsupported GPU unary operator");
    }
}

GpuValue GpuBody::binary(const ExprBinary& expr, const std::optional<GpuType>& expected, const GpuSite& site) {
    TokenType op = expr.op;
    std::optional<GpuType> arithmeticExpected;
    if (expected && arithmeticOperator(op) && !expected->is(GpuType::Kind::Matrix)) arithmeticExpected = expected;
    // Infer a width from the typed operand when the other side is an unsuffixed literal.
    GpuValue left;
    GpuValue right;
    if (literal(expr.left) && !literal(expr.right)) {
        std::optional<GpuType> wanted;
        if (arithmeticExpected && scalarComponent(*arithmeticExpected) == *arithmeticExpected) wanted = arithmeticExpected;
        right = expression(expr.right, wanted);
        left = expression(expr.left, scalarComponent(right.type));
    } else if (is<ExprInferredMember>(expr.left)) {
        right = expression(expr.right, arithmeticExpected);
        left = expression(expr.left, right.type);
    } else {
        std::optional<GpuType> wanted;
        if (arithmeticExpected && literal(expr.left)) wanted = scalarComponent(*arithmeticExpected);
        left = expression(expr.left, wanted);
        std::optional<GpuType> rightWanted;
        if (literal(expr.right)) rightWanted = scalarComponent(left.type);
        else if (is<ExprInferredMember>(expr.right)) rightWanted = left.type;
        right = expression(expr.right, rightWanted);
    }
    GpuType result = checkBinary(op, left.type, right.type, site);
    return gpuValue(result, render(op, left, right, result));
}

std::string GpuBody::render(TokenType op, const GpuValue& left, const GpuValue& right, const GpuType& result) const {
    std::string spelled = requireOperator(op);
    const GpuType* l = numericOf(left.type);
    const GpuType* r = numericOf(right.type);
    if (op == TokenType::STAR && (left.type.is(GpuType::Kind::Matrix) || right.type.is(GpuType::Kind::Matrix)) && !(l && l->width == 1) &&
        !(r && r->width == 1)) {
        return multiply(left, right);
    }
    bool vectorResult = result.is(GpuType::Kind::Numeric) && result.scalar == GpuScalar::BOOL && result.width > 1;
    if (vectorResult && target == GpuTarget::VULKAN) {
        // GLSL compares vectors through functions, both sides the same width.
        int32_t width = result.width;
        const char* function;
        switch (op) {
            case TokenType::LESS: function = "lessThan"; break;
            case TokenType::LESS_EQUAL: function = "lessThanEqual"; break;
            case TokenType::GREATER: function = "greaterThan"; break;
            case TokenType::GREATER_EQUAL: function = "greaterThanEqual"; break;
            case TokenType::EQUAL_EQUAL: function = "equal"; break;
            default: function = "notEqual";
        }
        return std::string(function) + "(" + spread(left, width) + ", " + spread(right, width) + ")";
    }
    if (op == TokenType::SHIFT_RIGHT_UNSIGNED && l && l->scalar == GpuScalar::INT) {
        // The same bits read without a sign, shifted, and read with it again.
        GpuType bits = GpuType::numeric(GpuScalar::UINT, l->width);
        return converted(result, "(" + converted(bits, left.code) + " " + spelled + " " + right.code + ")");
    }
    return "(" + left.code + " " + spelled + " " + right.code + ")";
}

/** [code] read as a [type]: what the shader languages write as a constructor or a cast. */
std::string GpuBody::converted(const GpuType& type, const std::string& code) const {
    if (target == GpuTarget::DIRECTX) return "((" + emitter.type(type) + ")(" + code + "))";
    return emitter.type(type) + "(" + code + ")";
}

std::string GpuBody::multiply(const GpuValue& left, const GpuValue& right) const {
    // Matrix products: column-major everywhere; DXIL stores each column as a row, so it multiplies on the other side.
    if (target == GpuTarget::DIRECTX) return "mul(" + right.code + ", " + left.code + ")";
    return "(" + left.code + " * " + right.code + ")";
}

std::string GpuBody::spread(const GpuValue& value, int32_t width) const {
    const GpuType& numeric = value.type;
    if (numeric.width == width) return value.code;
    GpuType vector = GpuType::numeric(numeric.scalar, width);
    return converted(vector, value.code);
}

GpuType GpuBody::checkBinary(TokenType op, const GpuType& left, const GpuType& right, const GpuSite& site) const {
    const GpuType* l = numericOf(left);
    const GpuType* r = numericOf(right);
    bool sameScalar = l && r && l->scalar == r->scalar;
    bool widths = l && r && (l->width == r->width || l->width == 1 || r->width == 1);
    int32_t width = std::max(l ? l->width : 1, r ? r->width : 1);
    if (left.is(GpuType::Kind::Matrix) || right.is(GpuType::Kind::Matrix)) {
        const GpuType& m = left.is(GpuType::Kind::Matrix) ? left : right;
        if (op == TokenType::STAR && left == right) return m;
        if (op == TokenType::STAR && left.is(GpuType::Kind::Matrix) && right == m.column()) return m.column();
        if (op == TokenType::STAR && right.is(GpuType::Kind::Matrix) && left == m.column()) return m.column();
        if ((op == TokenType::STAR || op == TokenType::SLASH) && right == gpuFloat() && left.is(GpuType::Kind::Matrix)) return m;
        if (op == TokenType::STAR && left == gpuFloat()) return m;
        if ((op == TokenType::PLUS || op == TokenType::MINUS) && left == right) return m;
        site.fail("operator " + operatorText(op) + " cannot combine " + left.text() + " and " + right.text());
    }
    switch (op) {
        case TokenType::AND_AND:
        case TokenType::OR_OR:
            site.require(left == gpuBool() && right == gpuBool(), "logical operators require Bool operands");
            return gpuBool();
        case TokenType::EQUAL_EQUAL:
        case TokenType::BANG_EQUAL: {
            bool plainEnum = false;
            if (left.is(GpuType::Kind::Named)) {
                if (const GpuAggregate* aggregate = program.findAggregate(left.name)) plainEnum = aggregate->plainEnum();
            }
            if (l && r && (l->width > 1 || r->width > 1)) {
                site.require(sameScalar && widths, "equality requires matching vectors");
                return GpuType::numeric(GpuScalar::BOOL, width);
            }
            site.require(left == right && (comparableScalar(left) || plainEnum), "equality requires matching scalar or plain enum operands");
            return gpuBool();
        }
        case TokenType::LESS:
        case TokenType::LESS_EQUAL:
        case TokenType::GREATER:
        case TokenType::GREATER_EQUAL:
            site.require(sameScalar && widths && arithmeticScalar(l->scalar), "ordering requires matching numeric operands");
            return width == 1 ? gpuBool() : GpuType::numeric(GpuScalar::BOOL, width);
        default: break;
    }
    if (arithmeticOperator(op)) {
        site.require(sameScalar && arithmeticScalar(l->scalar),
                     "operator " + operatorText(op) + " cannot combine " + left.text() + " and " + right.text());
        site.require(widths, "operator " + operatorText(op) + " requires compatible vector widths");
        if (integerOperator(op)) site.require(integerScalar(l->scalar), "operator " + operatorText(op) + " requires integers (use fmod for Float)");
        return GpuType::numeric(l->scalar, width);
    }
    site.fail(std::string("unsupported GPU binary operator ") + tokenTypeName(op));
}

GpuValue GpuBody::increment(const ExprIncDec& expr, const GpuSite& site) {
    GpuValue operand = expression(expr.target);
    bool numeric = operand.type == gpuInt() || operand.type == gpuUInt() || operand.type == gpuFloat();
    site.require(function != nullptr && operand.writable && numeric, "increment or decrement requires a writable numeric scalar");
    std::string op = expr.op == TokenType::PLUS_PLUS ? "++" : "--";
    std::string spelling = expr.prefix ? op + operand.code : operand.code + op;
    return gpuValue(operand.type, "(" + spelling + ")");
}

GpuValue GpuBody::member(const ExprMember& expr, const GpuSite& site) {
    site.require(!expr.nameExpr, "computed member names are unavailable on the GPU");
    if (const GpuAggregate* aggregate = staticAggregate(expr.target)) return makeCase(*aggregate, expr.name, {}, site);
    GpuValue target = expression(expr.target);
    if (target.type.is(GpuType::Kind::Numeric) && target.type.width > 1) {
        const std::string& mask = expr.name;
        bool position = std::all_of(mask.begin(), mask.end(), [](char c) { return contains("xyzw", c); });
        std::string axes = position ? "xyzw" : "rgba";
        bool valid = mask.size() >= 1 && mask.size() <= 4 && std::all_of(mask.begin(), mask.end(), [&](char c) {
                         size_t axis = axes.find(c);
                         return axis != std::string::npos && (int32_t)axis < target.type.width;
                     });
        site.require(valid, "invalid vector swizzle '" + mask + "'");
        std::set<char> distinct(mask.begin(), mask.end());
        return gpuValue(GpuType::numeric(target.type.scalar, (int32_t)mask.size()), target.code + "." + mask,
                        target.writable && distinct.size() == mask.size());
    }
    const GpuAggregate* aggregate = target.type.is(GpuType::Kind::Named) ? &program.aggregate(target.type.name) : nullptr;
    const GpuField* field = nullptr;
    if (aggregate) {
        for (const GpuField& candidate : aggregate->fields) {
            if (candidate.name == expr.name) {
                field = &candidate;
                break;
            }
        }
    }
    if (field == nullptr) site.fail(target.type.text() + " has no GPU field '" + expr.name + "'");
    return gpuValue(field->type, target.code + "." + emitter.field(field->name), target.writable && field->mutable_);
}

GpuValue GpuBody::index(const ExprIndex& expr, const GpuSite& site) {
    GpuValue target = expression(expr.target, std::nullopt, false, true);
    GpuValue offset = expression(expr.index, is<ExprIntLiteral>(expr.index) ? std::optional<GpuType>(gpuInt()) : std::nullopt);
    site.require(offset.type == gpuInt() || offset.type == gpuUInt(), "index requires Int or UInt");
    GpuType type;
    bool writable = false;
    if (!target.resource || *target.resource == GpuResource::UNIFORM) {
        switch (target.type.kind) {
            case GpuType::Kind::FixedArray:
                type = *target.type.element;
                writable = target.writable;
                break;
            case GpuType::Kind::Matrix:
                type = target.type.column();
                writable = target.writable;
                break;
            case GpuType::Kind::Numeric:
                site.require(target.type.width > 1, "only GPU vectors, matrices, arrays and buffers can be indexed");
                type = GpuType::numeric(target.type.scalar);
                writable = target.writable;
                break;
            default: site.fail(target.type.text() + " cannot be indexed");
        }
    } else {
        switch (*target.resource) {
            case GpuResource::STORAGE:
                type = target.type;
                writable = true;
                break;
            case GpuResource::READ_STORAGE:
            case GpuResource::CONSTANT:
                type = target.type;
                writable = false;
                break;
            case GpuResource::WORKGROUP:
                type = *target.type.element;
                writable = true;
                break;
            default: site.fail("a " + target.type.text() + " is read through its methods");
        }
    }
    return gpuValue(type, target.code + "[" + offset.code + "]", writable);
}

const GpuAggregate* GpuBody::staticAggregate(const Expr& target) const {
    const ExprIdentifier* identifier = as<ExprIdentifier>(target);
    if (identifier == nullptr) return nullptr;
    const GpuAggregate* aggregate = program.findAggregate(identifier->name);
    return lookup(identifier->name) ? nullptr : aggregate;
}

GpuValue GpuBody::method(const ExprMethodCall& expr, const GpuSite& site, bool effectAllowed) {
    site.require(expr.typeArgs.empty(), "GPU methods cannot take generic arguments");
    if (const GpuAggregate* aggregate = staticAggregate(expr.target)) return staticCall(*aggregate, expr.name, expr.args, site);
    GpuValue receiver = expression(expr.target, std::nullopt, false, true);
    if (receiver.type.is(GpuType::Kind::Texture)) return textureMethod(receiver, expr.name, expr.args, effectAllowed, site);
    site.require(!receiver.resource || *receiver.resource == GpuResource::UNIFORM, "a " + receiver.type.text() + " has no methods");
    std::string name = receiver.type.text() + "." + expr.name;
    const std::shared_ptr<GpuFunction>* callee = program.functions.get(name);
    if (callee == nullptr) site.fail("unknown GPU method '" + name + "'");
    site.require(effectAllowed || !(*callee)->mutableReceiver(), "a mutable method call must be a GPU statement");
    return call(**callee, receiver, expr.args, site);
}

// The common parser represents qualified names with its reserved "__" separator.
std::optional<std::pair<const GpuAggregate*, std::string>> GpuBody::qualifiedMember(const std::string& name) const {
    size_t separator = name.find("__");
    if (separator == std::string::npos || separator == 0) return std::nullopt;
    const GpuAggregate* owner = program.findAggregate(name.substr(0, separator));
    if (owner == nullptr) return std::nullopt;
    return std::make_pair(owner, name.substr(separator + 2));
}

GpuValue GpuBody::staticCall(const GpuAggregate& owner, const std::string& name, const std::vector<Expr>& args, const GpuSite& site) {
    const std::shared_ptr<GpuFunction>* callee = program.functions.get(owner.name + "." + name);
    if (callee != nullptr) return call(**callee, std::nullopt, args, site);
    return makeCase(owner, name, args, site);
}

GpuValue GpuBody::call(const GpuFunction& callee, const std::optional<GpuValue>& receiver, const std::vector<Expr>& args, const GpuSite& site) {
    site.require(function != nullptr, "global fin cannot call functions");
    site.require(!callee.stage, "shader entry points cannot be called");
    site.require(callee.receiver() == receiver.has_value(), "'" + callee.displayName() + "' has a different receiver form");
    site.require(!callee.mutableReceiver() || (receiver && receiver->writable), "mutable method needs a writable receiver");
    site.require(args.size() == callee.parameters.size(),
                 "expected " + std::to_string(callee.parameters.size()) + " argument(s), got " + std::to_string(args.size()));
    std::vector<std::string> values;
    std::vector<std::optional<GpuValue>> bound;
    if (receiver) values.push_back(receiver->code);
    for (size_t index = 0; index < args.size(); index++) {
        const GpuParameter& parameter = callee.parameters[index];
        std::optional<GpuResource> wanted = parameter.resource();
        if (!wanted) {
            values.push_back(expression(args[index], parameter.type).code);
            bound.push_back(std::nullopt);
            continue;
        }
        GpuValue value = expression(args[index], std::nullopt, false, true);
        bool fits;
        if (*wanted == GpuResource::READ_STORAGE) {
            // SPIR-V and DXIL hold every read-only buffer alike; Metal's constant space is its own.
            fits = value.resource == GpuResource::STORAGE || value.resource == GpuResource::READ_STORAGE ||
                   (target != GpuTarget::METAL && value.resource == GpuResource::CONSTANT);
        } else {
            fits = value.resource == *wanted;
        }
        site.require(fits && value.type == parameter.type, "'" + parameter.name + "' takes " + describe(*wanted) + " of " + parameter.type.text() +
                                                               ", got " + (value.resource ? describe(*value.resource) : std::string("a value")) +
                                                               " of " + value.type.text());
        if (target == GpuTarget::METAL) values.push_back(value.code);
        bound.push_back(value);
    }
    std::string symbol = emitter.instance(callee, bound);
    return gpuValue(callee.result, symbol + "(" + join(values, ", ") + ")");
}

const GpuCase& GpuBody::findCase(const GpuAggregate& aggregate, const std::string& name, const GpuSite& site) const {
    for (const GpuCase& candidate : aggregate.cases) {
        if (candidate.name == name) return candidate;
    }
    site.fail(aggregate.name + " has no case '" + name + "'");
}

GpuValue GpuBody::makeCase(const GpuAggregate& aggregate, const std::string& name, const std::vector<Expr>& args, const GpuSite& site) {
    const GpuCase& matched = findCase(aggregate, name, site);
    site.require(function != nullptr || !aggregate.tagged, "global fin cannot construct a tagged enum");
    std::vector<std::string> codes = arguments(args, matched.payload, site);
    return gpuValue(aggregate.type(), emitter.caseConstructor(aggregate, matched, codes));
}

GpuValue GpuBody::construct(const GpuType& type, const std::vector<Expr>& args, const GpuSite& site) {
    std::vector<std::string> parts;
    switch (type.kind) {
        case GpuType::Kind::Named: {
            const GpuAggregate& aggregate = program.aggregate(type.name);
            site.require(function != nullptr && aggregate.cases.empty(), "only packs can be constructed this way");
            std::vector<GpuType> types;
            for (const GpuField& field : aggregate.fields) types.push_back(field.type);
            parts = arguments(args, types, site);
            break;
        }
        case GpuType::Kind::Matrix: {
            if (args.size() == 1) {
                GpuValue diagonal = expression(args[0], gpuFloat());
                // A scalar makes a diagonal matrix (DXIL would fill every element).
                if (target == GpuTarget::DIRECTX) {
                    std::vector<std::string> identity;
                    for (int32_t c = 0; c < type.size; c++) {
                        for (int32_t r = 0; r < type.size; r++) identity.push_back(r == c ? "1.0f" : "0.0f");
                    }
                    return gpuValue(type, "((" + diagonal.code + ") * " + emitter.type(type) + "(" + join(identity, ", ") + "))");
                }
                parts = {diagonal.code};
            } else {
                parts = arguments(args, std::vector<GpuType>((size_t)type.size, type.column()), site);
            }
            break;
        }
        case GpuType::Kind::Numeric: {
            site.require(type != gpuUnit(), "cannot construct Unit");
            GpuType scalar = GpuType::numeric(type.scalar);
            if (args.size() == 1) {
                const Expr& single = args[0];
                bool literalScalar = literal(single) || (is<ExprDoubleLiteral>(single) && type.scalar == GpuScalar::FLOAT);
                GpuValue input = expression(single, literalScalar ? std::optional<GpuType>(scalar) : std::nullopt);
                const GpuType* numeric = numericOf(input.type);
                site.require(numeric && (numeric->width == 1 || numeric->width == type.width) && input.type != gpuUnit(),
                             "cannot construct " + type.text() + " from " + input.type.text());
                if (type.width > 1 && numeric->width == 1 && target == GpuTarget::DIRECTX) {
                    // Metal and GLSL accept vector splats; DXIL spreads a scalar by casting it.
                    std::string converted = numeric->scalar == type.scalar ? input.code : std::string(gpuShaderName(type.scalar)) + "(" + input.code + ")";
                    return gpuValue(type, "((" + emitter.type(type) + ")(" + converted + "))");
                }
                parts = {input.code};
            } else {
                // Components and smaller vectors joined into a vector: Float4(position, 1.0).
                int32_t count = 0;
                for (const Expr& arg : args) {
                    bool literalScalar = literal(arg) || is<ExprDoubleLiteral>(arg);
                    GpuValue value = expression(arg, literalScalar ? std::optional<GpuType>(scalar) : std::nullopt);
                    const GpuType* numeric = numericOf(value.type);
                    site.require(numeric && value.type != gpuUnit() &&
                                     (numeric->scalar == type.scalar || (arithmeticScalar(numeric->scalar) && arithmeticScalar(type.scalar))),
                                 type.text() + " is made of " + gpuSourceName(type.scalar) + " components, not " + value.type.text());
                    count += numeric->width;
                    // Each component converted explicitly: Int2(x, y) from Floats reads alike everywhere.
                    if (numeric->scalar == type.scalar) parts.push_back(value.code);
                    else parts.push_back(emitter.constructor(GpuType::numeric(type.scalar, numeric->width), {value.code}));
                }
                site.require(count == type.width, type.text() + " needs " + std::to_string(type.width) + " components, got " + std::to_string(count));
            }
            break;
        }
        default: site.fail("cannot construct " + type.text());
    }
    return gpuValue(type, emitter.constructor(type, parts));
}

std::vector<std::string> GpuBody::arguments(const std::vector<Expr>& args, const std::vector<GpuType>& types, const GpuSite& site) {
    site.require(args.size() == types.size(), "expected " + std::to_string(types.size()) + " argument(s), got " + std::to_string(args.size()));
    std::vector<std::string> codes;
    for (size_t index = 0; index < args.size(); index++) codes.push_back(expression(args[index], types[index]).code);
    return codes;
}

// ── Built-in functions ──

/** The arguments of a component-wise built-in, agreed on one type: literals take the others' scalar. */
std::pair<GpuType, std::vector<std::string>> GpuBody::generic(const std::vector<Expr>& args, bool integers, const GpuSite& site,
                                                              const std::string& name) {
    std::vector<std::optional<GpuValue>> typed(args.size());
    for (size_t index = 0; index < args.size(); index++) {
        if (!literal(args[index])) typed[index] = expression(args[index]);
    }
    std::vector<GpuType> known;
    for (const std::optional<GpuValue>& value : typed) {
        if (!value) continue;
        if (!value->type.is(GpuType::Kind::Numeric)) site.fail(name + " takes numbers, not " + value->type.text());
        known.push_back(value->type);
    }
    GpuScalar scalar = !known.empty() ? known.front().scalar : integers ? GpuScalar::INT : GpuScalar::FLOAT;
    site.require(std::all_of(known.begin(), known.end(), [&](const GpuType& t) { return t.scalar == scalar; }),
                 name + " needs arguments of one component type");
    site.require(scalar == GpuScalar::FLOAT || (integers && integerScalar(scalar)),
                 name + " takes " + (integers ? "Int, UInt or " : "") + "Float components");
    int32_t width = 1;
    if (!known.empty()) {
        width = known.front().width;
        for (const GpuType& t : known) width = std::max(width, t.width);
    }
    site.require(std::all_of(known.begin(), known.end(), [&](const GpuType& t) { return t.width == 1 || t.width == width; }),
                 name + " needs arguments of one width");
    for (size_t index = 0; index < args.size(); index++) {
        if (!typed[index]) typed[index] = expression(args[index], GpuType::numeric(scalar));
    }
    std::vector<std::string> codes;
    for (const std::optional<GpuValue>& value : typed) codes.push_back(spread(*value, width));
    return {GpuType::numeric(scalar, width), codes};
}

GpuValue GpuBody::intrinsic(const std::string& name, const std::vector<Expr>& args, const std::optional<GpuType>& expected, bool effectAllowed,
                            const GpuSite& site) {
    (void)expected;
    site.require(function != nullptr, "global fin cannot call " + name);
    if (const GpuIntrinsic* builtin = gpuIntrinsics().get(name)) {
        site.require((int64_t)args.size() == builtin->arity, name + " takes " + std::to_string(builtin->arity) + " argument(s)");
        auto [type, codes] = generic(args, builtin->integers, site, name);
        GpuType result;
        switch (builtin->result) {
            case GpuResultShape::SAME: result = type; break;
            case GpuResultShape::SCALAR: result = GpuType::numeric(type.scalar); break;
            case GpuResultShape::BOOL: result = GpuType::numeric(GpuScalar::BOOL, type.width); break;
        }
        const std::string& spelling = target == GpuTarget::METAL ? builtin->metal : target == GpuTarget::VULKAN ? builtin->glsl : builtin->hlsl;
        if (!spelling.empty()) return gpuValue(result, spelling + "(" + join(codes, ", ") + ")");
        if (name == "saturate") {
            return gpuValue(result, "clamp(" + codes[0] + ", " + emitter.constructor(type, {"0.0"}) + ", " + emitter.constructor(type, {"1.0"}) + ")");
        }
        if (name == "fmod") {
            std::string helper = emitter.helper("fmod", type);
            return gpuValue(result, helper + "(" + join(codes, ", ") + ")");
        }
        site.fail("internal: no spelling for " + name);
    }
    auto value = [&](size_t index, const std::optional<GpuType>& type = std::nullopt) { return expression(args.at(index), type); };
    auto arity = [&](size_t count) { site.require(args.size() == count, name + " takes " + std::to_string(count) + " argument(s)"); };
    if (name == "cross") {
        arity(2);
        GpuType float3 = GpuType::numeric(GpuScalar::FLOAT, 3);
        GpuValue a = value(0, float3);
        GpuValue b = value(1, float3);
        return gpuValue(float3, "cross(" + a.code + ", " + b.code + ")");
    }
    if (name == "refract") {
        arity(3);
        GpuValue incident = value(0);
        site.require(incident.type.is(GpuType::Kind::Numeric) && incident.type.scalar == GpuScalar::FLOAT, "refract takes Float vectors");
        GpuValue normal = value(1, incident.type);
        GpuValue ratio = value(2, gpuFloat());
        return gpuValue(incident.type, "refract(" + incident.code + ", " + normal.code + ", " + ratio.code + ")");
    }
    if (name == "select") {
        // select(whenFalse, whenTrue, condition), component by component when the condition is a vector.
        arity(3);
        auto [type, codes] = generic({args[0], args[1]}, true, site, name);
        GpuValue condition = value(2);
        const GpuType* flag = numericOf(condition.type);
        site.require(flag && flag->scalar == GpuScalar::BOOL && (flag->width == 1 || flag->width == type.width),
                     "select's condition is a Bool or a Bool vector as wide as its values");
        GpuType vector = GpuType::numeric(type.scalar, type.width);
        const std::string& no = codes[0];
        const std::string& yes = codes[1];
        switch (target) {
            case GpuTarget::METAL: return gpuValue(vector, "select(" + no + ", " + yes + ", " + condition.code + ")");
            case GpuTarget::VULKAN:
                if (flag->width == 1) return gpuValue(vector, "(" + condition.code + " ? " + yes + " : " + no + ")");
                return gpuValue(vector, "mix(" + no + ", " + yes + ", " + condition.code + ")");
            case GpuTarget::DIRECTX: return gpuValue(vector, "select(" + condition.code + ", " + yes + ", " + no + ")");
        }
    }
    if (name == "any" || name == "all") {
        arity(1);
        GpuValue vector = value(0);
        const GpuType* numeric = numericOf(vector.type);
        site.require(numeric && numeric->scalar == GpuScalar::BOOL, name + " takes a Bool vector");
        return gpuValue(gpuBool(), numeric->width == 1 ? vector.code : name + "(" + vector.code + ")");
    }
    if (name == "transpose") {
        arity(1);
        GpuValue matrix = value(0);
        site.require(matrix.type.is(GpuType::Kind::Matrix), "transpose takes a matrix");
        return gpuValue(matrix.type, "transpose(" + matrix.code + ")");
    }
    if (name == "determinant") {
        arity(1);
        GpuValue matrix = value(0);
        site.require(matrix.type.is(GpuType::Kind::Matrix), "determinant takes a matrix");
        return gpuValue(gpuFloat(), "determinant(" + matrix.code + ")");
    }
    if (name == "asFloat" || name == "asInt" || name == "asUInt") {
        arity(1);
        GpuValue input = value(0);
        const GpuType* numeric = numericOf(input.type);
        site.require(numeric && arithmeticScalar(numeric->scalar), name + " takes a 32-bit number");
        GpuScalar scalar = name == "asFloat" ? GpuScalar::FLOAT : name == "asInt" ? GpuScalar::INT : GpuScalar::UINT;
        site.require(numeric->scalar != scalar, name + " of a " + gpuSourceName(numeric->scalar) + " changes nothing");
        GpuType result = GpuType::numeric(scalar, numeric->width);
        switch (target) {
            case GpuTarget::METAL: return gpuValue(result, "as_type<" + emitter.type(result) + ">(" + input.code + ")");
            case GpuTarget::DIRECTX: return gpuValue(result, lowercase(name) + "(" + input.code + ")");
            case GpuTarget::VULKAN:
                if (scalar == GpuScalar::FLOAT) {
                    return gpuValue(result, std::string(numeric->scalar == GpuScalar::INT ? "int" : "uint") + "BitsToFloat(" + input.code + ")");
                }
                if (numeric->scalar == GpuScalar::FLOAT) {
                    return gpuValue(result, std::string("floatBitsTo") + (scalar == GpuScalar::INT ? "Int" : "Uint") + "(" + input.code + ")");
                }
                return gpuValue(result, emitter.type(result) + "(" + input.code + ")");
        }
    }
    if (name == "countBits" || name == "reverseBits") {
        arity(1);
        GpuValue input = value(0);
        const GpuType* numeric = numericOf(input.type);
        site.require(numeric && numeric->scalar == GpuScalar::UINT, name + " takes UInt components");
        bool count = name == "countBits";
        std::string spelling;
        switch (target) {
            case GpuTarget::METAL: spelling = count ? "popcount(" + input.code + ")" : "reverse_bits(" + input.code + ")"; break;
            case GpuTarget::VULKAN:
                spelling = count ? emitter.type(input.type) + "(bitCount(" + input.code + "))" : "bitfieldReverse(" + input.code + ")";
                break;
            case GpuTarget::DIRECTX: spelling = count ? "countbits(" + input.code + ")" : "reversebits(" + input.code + ")"; break;
        }
        return gpuValue(input.type, spelling);
    }
    if (name == "discardFragment" || name == "workgroupBarrier" || name == "storageBarrier") {
        arity(0);
        site.require(effectAllowed, name + "() is a statement");
        std::string spelling;
        if (name == "discardFragment") {
            spelling = target == GpuTarget::METAL ? "discard_fragment()" : "discard";
        } else if (name == "workgroupBarrier") {
            switch (target) {
                case GpuTarget::METAL: spelling = "threadgroup_barrier(mem_flags::mem_threadgroup)"; break;
                case GpuTarget::VULKAN: spelling = "barrier()"; break;
                case GpuTarget::DIRECTX: spelling = "GroupMemoryBarrierWithGroupSync()"; break;
            }
        } else {
            switch (target) {
                case GpuTarget::METAL: spelling = "threadgroup_barrier(mem_flags::mem_device)"; break;
                case GpuTarget::VULKAN: spelling = "memoryBarrierBuffer(), barrier()"; break;
                case GpuTarget::DIRECTX: spelling = "DeviceMemoryBarrierWithGroupSync()"; break;
            }
        }
        return gpuValue(gpuUnit(), spelling);
    }
    return atomic(name, args, effectAllowed, site);
}

/** `atomicAdd(counts[i], 1)` and its kin on an AtomicUInt / AtomicInt element: each answers the value before. */
GpuValue GpuBody::atomic(const std::string& name, const std::vector<Expr>& args, bool effectAllowed, const GpuSite& site) {
    bool store = name == "atomicStore";
    bool load = name == "atomicLoad";
    site.require(args.size() == (load ? 1u : 2u), name + " takes " + (load ? "an atomic element" : "an atomic element and a value"));
    GpuValue element = expression(args[0]);
    if (!element.type.is(GpuType::Kind::Atomic)) site.fail(name + " works on an AtomicUInt or AtomicInt element");
    GpuType valueType = element.type.value();
    std::optional<GpuValue> operand;
    if (!load) operand = expression(args[1], valueType);
    GpuType result = store ? gpuUnit() : valueType;
    site.require(!store || effectAllowed, "atomicStore is a statement");
    std::string operation = removePrefix(name, "atomic");
    std::string spelling;
    switch (target) {
        case GpuTarget::METAL:
            if (load) spelling = "atomic_load_explicit(&" + element.code + ", memory_order_relaxed)";
            else if (store) spelling = "atomic_store_explicit(&" + element.code + ", " + operand->code + ", memory_order_relaxed)";
            else if (operation == "Exchange") spelling = "atomic_exchange_explicit(&" + element.code + ", " + operand->code + ", memory_order_relaxed)";
            else spelling = "atomic_fetch_" + lowercase(operation) + "_explicit(&" + element.code + ", " + operand->code + ", memory_order_relaxed)";
            break;
        case GpuTarget::VULKAN:
            if (load) spelling = "atomicAdd(" + element.code + ", " + emitter.zero(valueType) + ")";
            else if (store) spelling = "atomicExchange(" + element.code + ", " + operand->code + ")";
            else spelling = "atomic" + operation + "(" + element.code + ", " + operand->code + ")";
            break;
        case GpuTarget::DIRECTX: {
            // DXIL's interlocked operations write the previous value to an out parameter.
            std::string before = temporary();
            line(emitter.type(valueType) + " " + before + ";");
            if (load) line("InterlockedOr(" + element.code + ", " + emitter.zero(valueType) + ", " + before + ");");
            else if (store) line("InterlockedExchange(" + element.code + ", " + operand->code + ", " + before + ");");
            else line("Interlocked" + operation + "(" + element.code + ", " + operand->code + ", " + before + ");");
            spelling = store ? "(void)0" : before;
            break;
        }
    }
    return gpuValue(result, spelling);
}

// ── Textures ──

GpuValue GpuBody::textureMethod(const GpuValue& texture, const std::string& name, const std::vector<Expr>& args, bool effectAllowed,
                                const GpuSite& site) {
    const GpuType& type = texture.type;
    site.require(gpuTextureMethods().contains(name), type.name + " has no method '" + name + "'");
    GpuTextureShape shape = type.shape;
    GpuType coordinate = GpuType::numeric(GpuScalar::FLOAT, gpuShapeCoordinates(shape));
    GpuType texel = type.depth() ? gpuFloat() : gpuFloat4();
    auto sampler = [&](size_t index, bool comparison) {
        if (index >= args.size()) site.fail(name + " needs a sampler");
        GpuValue value = expression(args[index], std::nullopt, false, true);
        site.require(value.resource == GpuResource::SAMPLER && value.type.comparison == comparison,
                     name + " takes a " + (comparison ? "CompareSampler" : "Sampler"));
        return value;
    };
    auto arity = [&](size_t count) { site.require(args.size() == count, type.name + "." + name + " takes " + std::to_string(count) + " argument(s)"); };
    auto sampled = [&] { site.require(!type.writable(), type.name + " is written, not sampled"); };
    bool layered = shape == GpuTextureShape::LAYERS;
    // Sampling: (sampler, uv[, layer], extra...)
    auto sampleCall = [&](const std::vector<GpuValue>& extra, const std::string& kind, bool comparison) {
        GpuValue smp = sampler(0, comparison);
        GpuValue uv = expression(args.at(1), coordinate);
        std::optional<GpuValue> layer;
        if (layered) layer = expression(args.at(2), gpuUInt());
        std::string combined = std::string("sampler") + gpuShapeGlsl(shape) + (comparison ? "Shadow" : "") + "(" + texture.code + ", " + smp.code + ")";
        std::string glslCoordinate;
        if (layered && comparison) glslCoordinate = "vec4(" + uv.code + ", float(" + layer->code + "), " + extra[0].code + ")";
        else if (layered) glslCoordinate = "vec3(" + uv.code + ", float(" + layer->code + "))";
        else if (comparison) glslCoordinate = "vec3(" + uv.code + ", " + extra[0].code + ")";
        else glslCoordinate = uv.code;
        std::string hlslCoordinate = layered ? "float3(" + uv.code + ", float(" + layer->code + "))" : uv.code;
        std::string metalLayer = layer ? ", " + layer->code : "";
        std::string depthPick = type.depth() && target == GpuTarget::VULKAN && !comparison ? ".r" : "";
        GpuType result = comparison ? gpuFloat() : texel;
        std::string spelled;
        switch (target) {
            case GpuTarget::METAL:
                if (kind == "sample") spelled = texture.code + ".sample(" + smp.code + ", " + uv.code + metalLayer + ")";
                else if (kind == "level") spelled = texture.code + ".sample(" + smp.code + ", " + uv.code + metalLayer + ", level(" + extra[0].code + "))";
                else if (kind == "bias") spelled = texture.code + ".sample(" + smp.code + ", " + uv.code + metalLayer + ", bias(" + extra[0].code + "))";
                else if (kind == "grad") {
                    spelled = texture.code + ".sample(" + smp.code + ", " + uv.code + metalLayer + ", gradient2d(" + extra[0].code + ", " + extra[1].code +
                              "))";
                } else {
                    spelled = texture.code + ".sample_compare(" + smp.code + ", " + uv.code + metalLayer + ", " + extra[0].code + ", level(0))";
                }
                break;
            case GpuTarget::VULKAN:
                if (kind == "sample") spelled = "texture(" + combined + ", " + glslCoordinate + ")" + depthPick;
                else if (kind == "level") spelled = "textureLod(" + combined + ", " + glslCoordinate + ", " + extra[0].code + ")" + depthPick;
                else if (kind == "bias") spelled = "texture(" + combined + ", " + glslCoordinate + ", " + extra[0].code + ")" + depthPick;
                else if (kind == "grad") {
                    spelled = "textureGrad(" + combined + ", " + glslCoordinate + ", " + extra[0].code + ", " + extra[1].code + ")" + depthPick;
                } else if (layered) {
                    spelled = "texture(" + combined + ", " + glslCoordinate + ")";
                } else {
                    spelled = "textureLod(" + combined + ", " + glslCoordinate + ", 0.0)";
                }
                break;
            case GpuTarget::DIRECTX:
                if (kind == "sample") spelled = texture.code + ".Sample(" + smp.code + ", " + hlslCoordinate + ")";
                else if (kind == "level") spelled = texture.code + ".SampleLevel(" + smp.code + ", " + hlslCoordinate + ", " + extra[0].code + ")";
                else if (kind == "bias") spelled = texture.code + ".SampleBias(" + smp.code + ", " + hlslCoordinate + ", " + extra[0].code + ")";
                else if (kind == "grad") {
                    spelled = texture.code + ".SampleGrad(" + smp.code + ", " + hlslCoordinate + ", " + extra[0].code + ", " + extra[1].code + ")";
                } else {
                    spelled = texture.code + ".SampleCmpLevelZero(" + smp.code + ", " + hlslCoordinate + ", " + extra[0].code + ")";
                }
                break;
        }
        return gpuValue(result, spelled);
    };
    size_t base = layered ? 3 : 2;
    if (name == "sample") {
        sampled();
        arity(base);
        return sampleCall({}, "sample", false);
    }
    if (name == "sampleLevel" || name == "sampleBias") {
        sampled();
        arity(base + 1);
        GpuValue extra = expression(args[base], gpuFloat());
        return sampleCall({extra}, name == "sampleLevel" ? "level" : "bias", false);
    }
    if (name == "sampleGrad") {
        sampled();
        arity(base + 2);
        site.require(shape == GpuTextureShape::PLANE, "sampleGrad takes a 2D texture");
        GpuValue dx = expression(args[base], coordinate);
        GpuValue dy = expression(args[base + 1], coordinate);
        return sampleCall({dx, dy}, "grad", false);
    }
    if (name == "sampleCompare") {
        site.require(type.depth(), "sampleCompare reads a depth texture");
        arity(base + 1);
        GpuValue reference = expression(args[base], gpuFloat());
        return sampleCall({reference}, "compare", true);
    }
    if (name == "gather") {
        sampled();
        arity(2);
        site.require(shape == GpuTextureShape::PLANE, "gather takes a 2D texture");
        GpuValue smp = sampler(0, false);
        GpuValue uv = expression(args[1], coordinate);
        switch (target) {
            case GpuTarget::METAL: return gpuValue(gpuFloat4(), texture.code + ".gather(" + smp.code + ", " + uv.code + ")");
            case GpuTarget::VULKAN: return gpuValue(gpuFloat4(), "textureGather(sampler2D(" + texture.code + ", " + smp.code + "), " + uv.code + ")");
            case GpuTarget::DIRECTX: return gpuValue(gpuFloat4(), texture.code + ".Gather(" + smp.code + ", " + uv.code + ")");
        }
    }
    if (name == "read") {
        site.require(type.access != GpuTextureAccess::WRITE && shape != GpuTextureShape::CUBE, type.name + " cannot be read by texel");
        GpuType texelCoordinate = GpuType::numeric(GpuScalar::UINT, shape == GpuTextureShape::VOLUME ? 3 : 2);
        if (args.empty()) site.fail("read takes a texel coordinate");
        GpuValue position = expression(args[0]);
        const GpuType* positionType = numericOf(position.type);
        site.require(positionType && positionType->width == texelCoordinate.width && integerScalar(positionType->scalar),
                     "read takes a " + texelCoordinate.text() + " (or Int) texel coordinate");
        std::optional<GpuValue> layer;
        if (layered) {
            if (args.size() < 2) site.fail("read takes the layer after the coordinate");
            layer = expression(args[1], gpuUInt());
        }
        size_t lodIndex = layered ? 2 : 1;
        site.require(args.size() <= lodIndex + 1, std::string("read takes a coordinate") + (layered ? ", a layer" : "") + " and an optional mip level");
        site.require(!type.writable() || args.size() == lodIndex, "a written texture is read at its only level");
        std::optional<GpuValue> lod;
        if (lodIndex < args.size()) lod = expression(args[lodIndex], gpuUInt());
        std::string lodCode = lod ? lod->code : "0";
        std::string coords = std::to_string(texelCoordinate.width);
        std::string spelled;
        switch (target) {
            case GpuTarget::METAL: {
                std::string c = emitter.type(texelCoordinate) + "(" + position.code + ")";
                std::string mid = layer ? ", " + layer->code : "";
                spelled = type.writable() ? texture.code + ".read(" + c + ")" : texture.code + ".read(" + c + mid + ", " + (lod ? lod->code : "0u") + ")";
                break;
            }
            case GpuTarget::VULKAN: {
                std::string ivec = "ivec" + coords + "(" + position.code + ")";
                std::string pick = type.depth() ? ".r" : "";
                if (type.writable()) spelled = "imageLoad(" + texture.code + ", " + ivec + ")";
                else if (layered) spelled = "texelFetch(" + texture.code + ", ivec3(" + ivec + ", int(" + layer->code + ")), int(" + lodCode + "))" + pick;
                else spelled = "texelFetch(" + texture.code + ", " + ivec + ", int(" + lodCode + "))" + pick;
                break;
            }
            case GpuTarget::DIRECTX: {
                std::string ints = "int" + coords + "(" + position.code + ")";
                if (type.writable()) spelled = texture.code + "[uint" + coords + "(" + position.code + ")]";
                else if (layered) spelled = texture.code + ".Load(int4(" + ints + ", int(" + layer->code + "), int(" + lodCode + ")))";
                else spelled = texture.code + ".Load(int" + std::to_string(texelCoordinate.width + 1) + "(" + ints + ", int(" + lodCode + ")))";
                break;
            }
        }
        return gpuValue(texel, spelled);
    }
    if (name == "write") {
        site.require(type.writable(), type.name + " cannot be written (use WriteTexture2D or ReadWriteTexture2D)");
        site.require(effectAllowed, "write is a statement");
        arity(2);
        GpuValue value = expression(args[0], gpuFloat4());
        GpuType texelCoordinate = GpuType::numeric(GpuScalar::UINT, shape == GpuTextureShape::VOLUME ? 3 : 2);
        GpuValue position = expression(args[1]);
        const GpuType* positionType = numericOf(position.type);
        site.require(positionType && positionType->width == texelCoordinate.width && integerScalar(positionType->scalar),
                     "write takes a value and a " + texelCoordinate.text() + " texel coordinate");
        std::string coords = std::to_string(texelCoordinate.width);
        switch (target) {
            case GpuTarget::METAL:
                return gpuValue(gpuUnit(), texture.code + ".write(" + value.code + ", " + emitter.type(texelCoordinate) + "(" + position.code + "))");
            case GpuTarget::VULKAN: return gpuValue(gpuUnit(), "imageStore(" + texture.code + ", ivec" + coords + "(" + position.code + "), " + value.code + ")");
            case GpuTarget::DIRECTX: return gpuValue(gpuUnit(), texture.code + "[uint" + coords + "(" + position.code + ")] = " + value.code);
        }
    }
    // size(), width(), height(), depth()
    arity(0);
    bool volume = shape == GpuTextureShape::VOLUME;
    site.require(name != "depth" || volume, "only 3D textures have a depth");
    GpuType sizeType = GpuType::numeric(GpuScalar::UINT, volume ? 3 : 2);
    std::string size;
    switch (target) {
        case GpuTarget::METAL:
            if (volume) size = "uint3(" + texture.code + ".get_width(), " + texture.code + ".get_height(), " + texture.code + ".get_depth())";
            else size = "uint2(" + texture.code + ".get_width(), " + texture.code + ".get_height())";
            break;
        case GpuTarget::VULKAN: {
            std::string raw = type.writable() ? "imageSize(" + texture.code + ")" : "textureSize(" + texture.code + ", 0)";
            size = layered ? "uvec2(" + raw + ".xy)" : emitter.type(sizeType) + "(" + raw + ")";
            break;
        }
        case GpuTarget::DIRECTX: size = emitter.sizeHelper(type) + "(" + texture.code + ")"; break;
    }
    if (name == "size") return gpuValue(sizeType, size);
    if (name == "width") return gpuValue(gpuUInt(), size + ".x");
    if (name == "height") return gpuValue(gpuUInt(), size + ".y");
    return gpuValue(gpuUInt(), size + ".z");
}

}  // namespace azora
