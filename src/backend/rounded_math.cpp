#include "base/float_parse.h"
// The kernel language of the rounded math routines: its parser, the
// interpreter's evaluator, and the translations to WebAssembly text and LLVM IR.
//
// A kernel text holds constants, tables and functions:
//
//   const NAME = 1.5                        a float or integer literal
//   table NAME: f64 = [1.0, 2.0, …]        f64 or i64 entries, read as NAME[i]
//   [inline | export] fn name(a: f64, n: i64) -> (f64, f64) { … }
//
// The types are f64, i64 and bool. Statements: `let a, b = …` (a name declared
// twice in a function is one variable, of one type), `a, b = …`, `if c { } else
// { }`, `while c { }` and `return …`. A call that returns several values may
// stand for them in an argument list, an assignment or a return. Operators bind
// as in Rust: unary `-` `!`, then `*` `/`, `+` `-`, `<<` `>>` (logical), `&`,
// `^`, `|`, comparisons, `&&`, `||`. Both operands of `&&` and `||` are always
// evaluated, so neither may hold an operation that is only defined when the
// other is false. i64 arithmetic wraps; `/` divides signed. Builtins: abs(f64),
// bits(f64) -> i64, fromBits(i64) -> f64, int(f64) -> i64 (truncating, only for
// values inside i64), float(i64) -> f64, sqrt(f64) (IEEE, correctly rounded) and
// select(bool, a, b). `inf` and `nan`
// name the f64 values. An integer literal stands for the f64 of the same value
// where an f64 is wanted.
//
// Every f64 operation is one IEEE operation rounded to nearest, so each backend
// computes the same bits: this file runs them one at a time, WebAssembly has an
// instruction for each, and LLVM receives them without fast-math flags, which
// keeps it from fusing or reordering them.
#include "backend/rounded_math.h"

#include "base/failure.h"
#include "base/text.h"

#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>

#if defined(__clang__)
#pragma clang fp contract(off)
#endif

namespace azora {
namespace RoundedMath {

/** Every function, each an exported routine of the kernels. */
constexpr Function kFunctions[] = {
    Function::Sin, Function::Cos, Function::Tan, Function::Asin, Function::Acos, Function::Atan,
    Function::Atan2, Function::Sinh, Function::Cosh, Function::Tanh, Function::Exp, Function::Exp2,
    Function::Log, Function::Log2, Function::Log10, Function::Pow, Function::Cbrt, Function::Hypot,
};

namespace {

// -- Tokens -------------------------------------------------------------------------------------

enum class TokenKind { Name, Int, Float, Punct, End };

struct Token {
    TokenKind kind = TokenKind::End;
    std::string text;
    uint64_t bits = 0;
    int line = 0;
};

[[noreturn]] void failAt(int line, const std::string& message) {
    fail("rounded math kernels, line " + str(line) + ": " + message);
}

bool isNameChar(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

Token numberToken(const std::string& text, int line) {
    Token token;
    token.text = text;
    token.line = line;
    bool hex = text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X');
    const char* first = text.data() + (hex ? 2 : 0);
    const char* last = text.data() + text.size();
    bool isFloat = hex ? text.find_first_of(".pP") != std::string::npos
                       : text.find_first_of(".eE") != std::string::npos;
    if (isFloat) {
        double value = 0;
        auto read = azora::readFloat(first, last, value, hex ? std::chars_format::hex : std::chars_format::general);
        if (read.ec != std::errc() || read.ptr != last) failAt(line, "bad float '" + text + "'");
        token.kind = TokenKind::Float;
        token.bits = std::bit_cast<uint64_t>(value);
    } else {
        uint64_t value = 0;
        auto read = std::from_chars(first, last, value, hex ? 16 : 10);
        if (read.ec != std::errc() || read.ptr != last) failAt(line, "bad integer '" + text + "'");
        token.kind = TokenKind::Int;
        token.bits = value;
    }
    return token;
}

std::vector<Token> tokenize(const char* text) {
    std::vector<Token> tokens;
    int line = 1;
    const char* at = text;
    while (*at) {
        char c = *at;
        if (c == '\n') {
            line++;
            at++;
        } else if (c == ' ' || c == '\t' || c == '\r') {
            at++;
        } else if (c == '/' && at[1] == '/') {
            while (*at && *at != '\n') at++;
        } else if (c >= '0' && c <= '9') {
            const char* start = at;
            bool hex = c == '0' && (at[1] == 'x' || at[1] == 'X');
            while (*at) {
                char d = *at;
                char exponent = hex ? 'p' : 'e';
                if ((d == '+' || d == '-') && (at[-1] == exponent || at[-1] == exponent - 32)) {
                    at++;
                } else if (isNameChar(d) || d == '.') {
                    at++;
                } else {
                    break;
                }
            }
            tokens.push_back(numberToken(std::string(start, at), line));
        } else if (isNameChar(c)) {
            const char* start = at;
            while (isNameChar(*at)) at++;
            tokens.push_back(Token{TokenKind::Name, std::string(start, at), 0, line});
        } else {
            static const char* const pairs[] = {"->", "==", "!=", "<=", ">=", "&&", "||", "<<", ">>"};
            std::string punct(1, c);
            for (const char* pair : pairs) {
                if (c == pair[0] && at[1] == pair[1]) punct = pair;
            }
            if (punct.size() == 1 && std::string("(){}[],:=+-*/&|^<>!").find(c) == std::string::npos) {
                failAt(line, std::string("unexpected '") + c + "'");
            }
            at += punct.size();
            tokens.push_back(Token{TokenKind::Punct, punct, 0, line});
        }
    }
    tokens.push_back(Token{TokenKind::End, "", 0, line});
    return tokens;
}

// -- The program --------------------------------------------------------------------------------

enum class Type : uint8_t { F64, I64, Bool };

const char* typeName(Type type) {
    return type == Type::F64 ? "f64" : type == Type::I64 ? "i64" : "bool";
}

enum class Op : uint8_t {
    Add, Sub, Mul, Div, BitAnd, BitOr, BitXor, Shl, Shr, Eq, Ne, Lt, Le, Gt, Ge, And, Or
};

enum class Builtin : uint8_t { Abs, Bits, FromBits, Int, Float, Sqrt, Select };

enum class ExprKind : uint8_t { Literal, Local, Neg, Not, Binary, Builtin, Index, Call };

struct Expr {
    ExprKind kind = ExprKind::Literal;
    /** The type of the value; for a call, of its first result. */
    Type type = Type::F64;
    /** A literal's bits: an f64's IEEE bits, an i64, or 0/1. */
    uint64_t bits = 0;
    /** An integer literal, which may stand for an f64. */
    bool intLiteral = false;
    Op op = Op::Add;
    Builtin builtin = Builtin::Abs;
    /** A local's slot, a table's or a function's index. */
    int index = 0;
    std::vector<Expr*> args;
    int line = 0;
};

enum class StmtKind : uint8_t { Assign, If, While, Return };

struct Stmt {
    StmtKind kind = StmtKind::Assign;
    std::vector<int> targets;
    std::vector<Expr*> values;
    Expr* cond = nullptr;
    std::vector<Stmt*> body;
    std::vector<Stmt*> otherwise;
};

struct Func {
    std::string name;
    bool isInline = false;
    bool exported = false;
    std::vector<Type> params;
    std::vector<Type> results;
    std::vector<Type> slotTypes;
    std::vector<std::string> slotNames;
    std::vector<Stmt*> body;
    std::set<int> calls;
    std::set<int> tables;
    /** Whether the body takes a square root (LLVM: `@llvm.sqrt.f64`). */
    bool sqrt = false;
    /** Where the body's `{` is, for the second pass. */
    size_t bodyAt = 0;
};

struct Table {
    std::string name;
    Type type = Type::F64;
    std::vector<uint64_t> values;
};

constexpr int kMaxSlots = 64;
constexpr int kMaxValues = 8;

struct Program {
    std::vector<Func> funcs;
    std::vector<Table> tables;
    std::map<std::string, int> funcIndex;
    std::map<std::string, int> tableIndex;
    std::map<std::string, Expr> constants;
    std::deque<Expr> exprs;
    std::deque<Stmt> stmts;
};

// -- The parser ---------------------------------------------------------------------------------

class Parser {
public:
    Parser(Program& program, std::vector<Token> tokens) : p_(program), tokens_(std::move(tokens)) {}

    void parse() {
        // First the constants, tables and signatures, so a body may call a later function.
        while (peek().kind != TokenKind::End) {
            if (accept("const")) {
                std::string name = expectName();
                expect("=");
                p_.constants[name] = literal();
            } else if (accept("table")) {
                tableItem();
            } else {
                signature();
            }
        }
        for (Func& func : p_.funcs) {
            at_ = func.bodyAt;
            func_ = &func;
            func.body = block();
        }
    }

private:
    Program& p_;
    std::vector<Token> tokens_;
    size_t at_ = 0;
    Func* func_ = nullptr;

    const Token& peek(size_t ahead = 0) const { return tokens_[std::min(at_ + ahead, tokens_.size() - 1)]; }
    const Token& next() { return tokens_[at_ < tokens_.size() - 1 ? at_++ : at_]; }

    bool is(const char* text, size_t ahead = 0) const {
        const Token& token = peek(ahead);
        return (token.kind == TokenKind::Punct || token.kind == TokenKind::Name) && token.text == text;
    }

    bool accept(const char* text) {
        if (!is(text)) return false;
        at_++;
        return true;
    }

    void expect(const char* text) {
        if (!accept(text)) failAt(peek().line, std::string("expected '") + text + "', found '" + peek().text + "'");
    }

    std::string expectName() {
        if (peek().kind != TokenKind::Name) failAt(peek().line, "expected a name, found '" + peek().text + "'");
        return next().text;
    }

    Type type() {
        int line = peek().line;
        std::string name = expectName();
        if (name == "f64") return Type::F64;
        if (name == "i64") return Type::I64;
        if (name == "bool") return Type::Bool;
        failAt(line, "unknown type '" + name + "'");
    }

    Expr* make(ExprKind kind, Type type, int line) {
        Expr& expr = p_.exprs.emplace_back();
        expr.kind = kind;
        expr.type = type;
        expr.line = line;
        return &expr;
    }

    Stmt* makeStmt(StmtKind kind) {
        Stmt& stmt = p_.stmts.emplace_back();
        stmt.kind = kind;
        return &stmt;
    }

    /** A number, `inf` or `nan`, with an optional `-`. */
    Expr literal() {
        int line = peek().line;
        bool negative = accept("-");
        Expr expr;
        expr.line = line;
        const Token& token = next();
        if (token.kind == TokenKind::Float) {
            expr.bits = token.bits;
        } else if (token.kind == TokenKind::Int) {
            expr.type = Type::I64;
            expr.intLiteral = true;
            expr.bits = token.bits;
        } else if (token.kind == TokenKind::Name && token.text == "inf") {
            expr.bits = std::bit_cast<uint64_t>(std::numeric_limits<double>::infinity());
        } else if (token.kind == TokenKind::Name && token.text == "nan") {
            expr.bits = std::bit_cast<uint64_t>(std::numeric_limits<double>::quiet_NaN());
        } else {
            failAt(line, "expected a literal, found '" + token.text + "'");
        }
        if (negative) expr.bits = expr.type == Type::F64 ? expr.bits ^ (uint64_t{1} << 63) : 0 - expr.bits;
        return expr;
    }

    void tableItem() {
        Table table;
        table.name = expectName();
        expect(":");
        table.type = type();
        expect("=");
        expect("[");
        while (!accept("]")) {
            Expr value = literal();
            if (table.type == Type::F64 && value.intLiteral) value = asFloat(value);
            if (value.type != table.type) failAt(value.line, "a " + std::string(typeName(value.type)) + " in table " + table.name);
            table.values.push_back(value.bits);
            if (!is("]")) expect(",");
            else accept(",");
        }
        p_.tableIndex[table.name] = (int)p_.tables.size();
        p_.tables.push_back(std::move(table));
    }

    void signature() {
        Func func;
        func.isInline = accept("inline");
        func.exported = !func.isInline && accept("export");
        expect("fn");
        func.name = expectName();
        expect("(");
        while (!accept(")")) {
            std::string name = expectName();
            expect(":");
            Type t = type();
            func.params.push_back(t);
            func.slotTypes.push_back(t);
            func.slotNames.push_back(name);
            if (!is(")")) expect(",");
        }
        if (accept("->")) {
            if (accept("(")) {
                while (!accept(")")) {
                    func.results.push_back(type());
                    if (!is(")")) expect(",");
                }
            } else {
                func.results.push_back(type());
            }
        }
        if (func.results.empty() || func.results.size() > kMaxValues) failAt(peek().line, func.name + ": 1 to 8 results");
        func.bodyAt = at_;
        // skip the body
        expect("{");
        for (int depth = 1; depth > 0;) {
            if (peek().kind == TokenKind::End) failAt(peek().line, "unclosed body of " + func.name);
            if (is("{")) depth++;
            if (is("}")) depth--;
            at_++;
        }
        if (p_.funcIndex.count(func.name)) failAt(peek().line, "two functions named " + func.name);
        p_.funcIndex[func.name] = (int)p_.funcs.size();
        p_.funcs.push_back(std::move(func));
    }

    // -- Statements

    std::vector<Stmt*> block() {
        expect("{");
        std::vector<Stmt*> stmts;
        while (!accept("}")) stmts.push_back(statement());
        return stmts;
    }

    int slotFor(const std::string& name, Type type, bool declare, int line) {
        for (size_t i = 0; i < func_->slotNames.size(); i++) {
            if (func_->slotNames[i] != name) continue;
            if (func_->slotTypes[i] != type) {
                failAt(line, name + " is " + typeName(func_->slotTypes[i]) + ", not " + typeName(type));
            }
            return (int)i;
        }
        if (!declare) failAt(line, "unknown variable " + name);
        func_->slotNames.push_back(name);
        func_->slotTypes.push_back(type);
        if (func_->slotTypes.size() > kMaxSlots) failAt(line, func_->name + " has more than 64 variables");
        return (int)func_->slotTypes.size() - 1;
    }

    /** Values for [want] types, single-valued ones made to fit them; or for any types when want is null. */
    std::vector<Expr*> valueList(const std::vector<Type>* want, int line) {
        std::vector<Expr*> values;
        do {
            values.push_back(expression());
        } while (accept(","));
        std::vector<Type> types = typesOf(values);
        if (want) {
            if (types.size() != want->size()) {
                failAt(line, str((int)types.size()) + " values where " + str((int)want->size()) + " are wanted");
            }
            fitValues(values, *want, line);
        }
        return values;
    }

    void fitValues(std::vector<Expr*>& values, const std::vector<Type>& want, int line) {
        size_t at = 0;
        for (Expr*& value : values) {
            if (value->kind == ExprKind::Call) {
                const Func& callee = p_.funcs[value->index];
                for (Type t : callee.results) {
                    if (t != want[at]) failAt(line, std::string("a ") + typeName(t) + " where a " + typeName(want[at]) + " is wanted");
                    at++;
                }
            } else {
                value = fit(value, want[at]);
                at++;
            }
        }
    }

    std::vector<Type> typesOf(const std::vector<Expr*>& values) {
        std::vector<Type> types;
        for (const Expr* value : values) {
            if (value->kind == ExprKind::Call) {
                for (Type t : p_.funcs[value->index].results) types.push_back(t);
            } else {
                types.push_back(value->type);
            }
        }
        if (types.size() > kMaxValues) failAt(values.front()->line, "more than 8 values");
        return types;
    }

    Stmt* statement() {
        int line = peek().line;
        if (accept("if")) {
            Stmt* stmt = makeStmt(StmtKind::If);
            stmt->cond = condition();
            stmt->body = block();
            if (accept("else")) {
                if (is("if")) {
                    stmt->otherwise.push_back(statement());
                } else {
                    stmt->otherwise = block();
                }
            }
            return stmt;
        }
        if (accept("while")) {
            Stmt* stmt = makeStmt(StmtKind::While);
            stmt->cond = condition();
            stmt->body = block();
            return stmt;
        }
        if (accept("return")) {
            Stmt* stmt = makeStmt(StmtKind::Return);
            stmt->values = valueList(&func_->results, line);
            return stmt;
        }
        bool declare = accept("let");
        std::vector<std::string> names;
        do {
            names.push_back(expectName());
        } while (accept(","));
        expect("=");
        Stmt* stmt = makeStmt(StmtKind::Assign);
        if (declare) {
            stmt->values = valueList(nullptr, line);
            std::vector<Type> types = typesOf(stmt->values);
            if (types.size() != names.size()) failAt(line, str((int)types.size()) + " values for " + str((int)names.size()) + " names");
            for (size_t i = 0; i < names.size(); i++) {
                // an integer literal declares an i64
                stmt->targets.push_back(slotFor(names[i], types[i], true, line));
            }
        } else {
            std::vector<Type> want;
            for (const std::string& name : names) {
                int slot = -1;
                for (size_t i = 0; i < func_->slotNames.size(); i++) {
                    if (func_->slotNames[i] == name) slot = (int)i;
                }
                if (slot < 0) failAt(line, "unknown variable " + name);
                stmt->targets.push_back(slot);
                want.push_back(func_->slotTypes[slot]);
            }
            stmt->values = valueList(&want, line);
        }
        return stmt;
    }

    Expr* condition() {
        Expr* cond = expression();
        if (cond->kind == ExprKind::Call || cond->type != Type::Bool) failAt(cond->line, "a condition must be a bool");
        return cond;
    }

    // -- Expressions

    Expr asFloat(const Expr& literal) {
        int64_t value = (int64_t)literal.bits;
        double converted = (double)value;
        if ((int64_t)converted != value || std::fabs(converted) > 9007199254740992.0) {
            failAt(literal.line, "integer literal not exact as an f64");
        }
        Expr expr = literal;
        expr.type = Type::F64;
        expr.intLiteral = false;
        expr.bits = std::bit_cast<uint64_t>(converted);
        return expr;
    }

    /** [expr] as a [type] value: an integer literal becomes an f64 one. */
    Expr* fit(Expr* expr, Type type) {
        if (expr->kind == ExprKind::Call && p_.funcs[expr->index].results.size() != 1) {
            failAt(expr->line, "a call with several results where one value is wanted");
        }
        if (expr->type == type) return expr;
        if (expr->intLiteral && type == Type::F64) {
            Expr* converted = make(ExprKind::Literal, Type::F64, expr->line);
            *converted = asFloat(*expr);
            return converted;
        }
        failAt(expr->line, std::string("a ") + typeName(expr->type) + " where a " + typeName(type) + " is wanted");
    }

    Expr* single(Expr* expr) {
        if (expr->kind == ExprKind::Call && p_.funcs[expr->index].results.size() != 1) {
            failAt(expr->line, "a call with several results where one value is wanted");
        }
        return expr;
    }

    Expr* expression() { return binary(0); }

    Expr* binary(int level) {
        static const std::vector<std::vector<std::pair<const char*, Op>>> levels = {
            {{"||", Op::Or}},
            {{"&&", Op::And}},
            {{"==", Op::Eq}, {"!=", Op::Ne}, {"<=", Op::Le}, {">=", Op::Ge}, {"<", Op::Lt}, {">", Op::Gt}},
            {{"|", Op::BitOr}},
            {{"^", Op::BitXor}},
            {{"&", Op::BitAnd}},
            {{"<<", Op::Shl}, {">>", Op::Shr}},
            {{"+", Op::Add}, {"-", Op::Sub}},
            {{"*", Op::Mul}, {"/", Op::Div}},
        };
        if (level == (int)levels.size()) return unary();
        Expr* left = binary(level + 1);
        while (true) {
            const std::pair<const char*, Op>* found = nullptr;
            for (const auto& entry : levels[level]) {
                if (peek().kind == TokenKind::Punct && peek().text == entry.first) found = &entry;
            }
            if (!found) return left;
            int line = next().line;
            Expr* right = binary(level + 1);
            left = combine(found->second, single(left), single(right), line);
            if (level == 2) {
                // comparisons do not chain
                for (const auto& entry : levels[level]) {
                    if (peek().kind == TokenKind::Punct && peek().text == entry.first) failAt(line, "comparisons do not chain");
                }
                return left;
            }
        }
    }

    Expr* combine(Op op, Expr* left, Expr* right, int line) {
        if (left->type != right->type) {
            if (left->intLiteral) left = fit(left, right->type);
            else if (right->intLiteral) right = fit(right, left->type);
        }
        if (left->type != right->type) {
            failAt(line, std::string("operands ") + typeName(left->type) + " and " + typeName(right->type));
        }
        Type t = left->type;
        Type result = t;
        switch (op) {
        case Op::Add: case Op::Sub: case Op::Mul: case Op::Div:
            if (t == Type::Bool) failAt(line, "arithmetic on bool");
            break;
        case Op::BitAnd: case Op::BitOr: case Op::BitXor: case Op::Shl: case Op::Shr:
            if (t != Type::I64) failAt(line, "bit operations take i64");
            break;
        case Op::Eq: case Op::Ne:
            result = Type::Bool;
            break;
        case Op::Lt: case Op::Le: case Op::Gt: case Op::Ge:
            if (t == Type::Bool) failAt(line, "ordering bools");
            result = Type::Bool;
            break;
        case Op::And: case Op::Or:
            if (t != Type::Bool) failAt(line, "&& and || take bool");
            break;
        }
        Expr* expr = make(ExprKind::Binary, result, line);
        expr->op = op;
        expr->args = {left, right};
        return expr;
    }

    Expr* unary() {
        int line = peek().line;
        if (accept("-")) {
            Expr* operand = single(unary());
            if (operand->kind == ExprKind::Literal) {
                Expr* folded = make(ExprKind::Literal, operand->type, line);
                *folded = *operand;
                folded->bits = operand->type == Type::F64 ? operand->bits ^ (uint64_t{1} << 63) : 0 - operand->bits;
                return folded;
            }
            if (operand->type == Type::Bool) failAt(line, "negating a bool");
            Expr* expr = make(ExprKind::Neg, operand->type, line);
            expr->args = {operand};
            return expr;
        }
        if (accept("!")) {
            Expr* operand = single(unary());
            if (operand->type != Type::Bool) failAt(line, "! takes a bool");
            Expr* expr = make(ExprKind::Not, Type::Bool, line);
            expr->args = {operand};
            return expr;
        }
        return primary();
    }

    Expr* primary() {
        int line = peek().line;
        const Token& token = peek();
        if (token.kind == TokenKind::Int || token.kind == TokenKind::Float) {
            Expr* expr = make(ExprKind::Literal, Type::F64, line);
            *expr = literal();
            return expr;
        }
        if (accept("(")) {
            Expr* expr = single(expression());
            expect(")");
            return expr;
        }
        std::string name = expectName();
        if (name == "true" || name == "false") {
            Expr* expr = make(ExprKind::Literal, Type::Bool, line);
            expr->bits = name == "true";
            return expr;
        }
        if (name == "inf" || name == "nan") {
            at_--;
            Expr* expr = make(ExprKind::Literal, Type::F64, line);
            *expr = literal();
            return expr;
        }
        if (accept("[")) {
            auto table = p_.tableIndex.find(name);
            if (table == p_.tableIndex.end()) failAt(line, "unknown table " + name);
            Expr* index = fit(single(expression()), Type::I64);
            expect("]");
            Expr* expr = make(ExprKind::Index, p_.tables[table->second].type, line);
            expr->index = table->second;
            expr->args = {index};
            func_->tables.insert(table->second);
            return expr;
        }
        if (accept("(")) return call(name, line);
        auto constant = p_.constants.find(name);
        if (constant != p_.constants.end()) {
            Expr* expr = make(ExprKind::Literal, constant->second.type, line);
            *expr = constant->second;
            expr->line = line;
            return expr;
        }
        for (size_t i = 0; i < func_->slotNames.size(); i++) {
            if (func_->slotNames[i] == name) {
                Expr* expr = make(ExprKind::Local, func_->slotTypes[i], line);
                expr->index = (int)i;
                return expr;
            }
        }
        failAt(line, "unknown name " + name);
    }

    Expr* call(const std::string& name, int line) {
        std::vector<Expr*> args;
        while (!accept(")")) {
            args.push_back(expression());
            if (!is(")")) expect(",");
        }
        static const std::map<std::string, Builtin> builtins = {
            {"abs", Builtin::Abs}, {"bits", Builtin::Bits}, {"fromBits", Builtin::FromBits},
            {"int", Builtin::Int}, {"float", Builtin::Float}, {"sqrt", Builtin::Sqrt},
            {"select", Builtin::Select},
        };
        auto builtin = builtins.find(name);
        if (builtin != builtins.end()) {
            Builtin which = builtin->second;
            size_t count = which == Builtin::Select ? 3 : 1;
            if (args.size() != count) failAt(line, name + " takes " + str((int)count) + " arguments");
            for (Expr*& arg : args) arg = single(arg);
            Type result = Type::F64;
            switch (which) {
            case Builtin::Abs: args[0] = fit(args[0], Type::F64); result = Type::F64; break;
            case Builtin::Bits: args[0] = fit(args[0], Type::F64); result = Type::I64; break;
            case Builtin::FromBits: args[0] = fit(args[0], Type::I64); result = Type::F64; break;
            case Builtin::Int: args[0] = fit(args[0], Type::F64); result = Type::I64; break;
            case Builtin::Float: args[0] = fit(args[0], Type::I64); result = Type::F64; break;
            case Builtin::Sqrt:
                args[0] = fit(args[0], Type::F64);
                result = Type::F64;
                func_->sqrt = true;
                break;
            case Builtin::Select:
                args[0] = fit(args[0], Type::Bool);
                if (args[1]->type != args[2]->type) {
                    if (args[1]->intLiteral) args[1] = fit(args[1], args[2]->type);
                    else args[2] = fit(args[2], args[1]->type);
                }
                result = args[1]->type;
                break;
            }
            Expr* expr = make(ExprKind::Builtin, result, line);
            expr->builtin = which;
            expr->args = args;
            return expr;
        }
        auto found = p_.funcIndex.find(name);
        if (found == p_.funcIndex.end()) failAt(line, "unknown function " + name);
        const Func& callee = p_.funcs[found->second];
        std::vector<Type> want = callee.params;
        if (typesOf(args).size() != want.size()) failAt(line, name + " takes " + str((int)want.size()) + " values");
        fitValues(args, want, line);
        Expr* expr = make(ExprKind::Call, callee.results[0], line);
        expr->index = found->second;
        expr->args = args;
        func_->calls.insert(found->second);
        return expr;
    }
};

const Program& program() {
    static std::unique_ptr<Program> parsed;
    static std::once_flag once;
    std::call_once(once, [] {
        auto made = std::make_unique<Program>();
        Parser(*made, tokenize(kernelText)).parse();
        for (Function function : kFunctions) {
            auto found = made->funcIndex.find(nameOf(function));
            if (found == made->funcIndex.end() || !made->funcs[found->second].exported) {
                fail(std::string("rounded math kernels: no exported ") + nameOf(function));
            }
        }
        parsed = std::move(made);
    });
    return *parsed;
}

int functionIndex(Function function) { return program().funcIndex.at(nameOf(function)); }

// -- The evaluator ------------------------------------------------------------------------------

class Evaluator {
public:
    explicit Evaluator(const Program& program) : p_(program) {}

    void call(int index, const uint64_t* args, uint64_t* results) const {
        const Func& func = p_.funcs[index];
        // every variable a function has, the parameters first, and nothing more
        std::array<uint64_t, kMaxSlots> slots;
        for (size_t i = 0; i < func.params.size(); i++) slots[i] = args[i];
        for (size_t i = func.params.size(); i < func.slotTypes.size(); i++) slots[i] = 0;
        if (!run(func.body, slots.data(), results)) fail("rounded math: " + func.name + " ends without a return");
    }

private:
    const Program& p_;

    static double f(uint64_t bits) { return std::bit_cast<double>(bits); }
    static uint64_t b(double value) { return std::bit_cast<uint64_t>(value); }

    /** Writes the values of [values] to [out]; returns how many. */
    int values(const std::vector<Expr*>& values, uint64_t* slots, uint64_t* out) const {
        int count = 0;
        for (const Expr* value : values) {
            if (value->kind == ExprKind::Call) {
                count += callExpr(*value, slots, out + count);
            } else {
                out[count++] = eval(*value, slots);
            }
        }
        return count;
    }

    int callExpr(const Expr& expr, uint64_t* slots, uint64_t* out) const {
        std::array<uint64_t, kMaxValues> args;
        values(expr.args, slots, args.data());
        call(expr.index, args.data(), out);
        return (int)p_.funcs[expr.index].results.size();
    }

    uint64_t eval(const Expr& expr, uint64_t* slots) const {
        switch (expr.kind) {
        case ExprKind::Literal:
            return expr.bits;
        case ExprKind::Local:
            return slots[expr.index];
        case ExprKind::Neg: {
            uint64_t v = eval(*expr.args[0], slots);
            return expr.type == Type::F64 ? b(-f(v)) : 0 - v;
        }
        case ExprKind::Not:
            return eval(*expr.args[0], slots) ? 0 : 1;
        case ExprKind::Binary:
            return binary(expr, eval(*expr.args[0], slots), eval(*expr.args[1], slots));
        case ExprKind::Builtin: {
            uint64_t v = eval(*expr.args[0], slots);
            switch (expr.builtin) {
            case Builtin::Abs: return v & ~(uint64_t{1} << 63);
            case Builtin::Bits: return v;
            case Builtin::FromBits: return v;
            case Builtin::Int: return (uint64_t)(int64_t)f(v);
            case Builtin::Float: return b((double)(int64_t)v);
            case Builtin::Sqrt: return b(std::sqrt(f(v)));
            case Builtin::Select: return v ? eval(*expr.args[1], slots) : eval(*expr.args[2], slots);
            }
            AZORA_UNREACHABLE();
        }
        case ExprKind::Index: {
            const Table& table = p_.tables[expr.index];
            uint64_t i = eval(*expr.args[0], slots);
            if (i >= table.values.size()) fail("rounded math: " + table.name + "[" + str((long long)(int64_t)i) + "]");
            return table.values[i];
        }
        case ExprKind::Call: {
            std::array<uint64_t, kMaxValues> out;
            callExpr(expr, slots, out.data());
            return out[0];
        }
        }
        AZORA_UNREACHABLE();
    }

    static uint64_t binary(const Expr& expr, uint64_t x, uint64_t y) {
        Type t = expr.args[0]->type;
        if (t == Type::F64) {
            double a = f(x), c = f(y);
            switch (expr.op) {
            case Op::Add: return b(a + c);
            case Op::Sub: return b(a - c);
            case Op::Mul: return b(a * c);
            case Op::Div: return b(a / c);
            case Op::Eq: return a == c;
            case Op::Ne: return a != c;
            case Op::Lt: return a < c;
            case Op::Le: return a <= c;
            case Op::Gt: return a > c;
            case Op::Ge: return a >= c;
            default: break;
            }
        } else if (t == Type::I64) {
            int64_t a = (int64_t)x, c = (int64_t)y;
            switch (expr.op) {
            case Op::Add: return x + y;
            case Op::Sub: return x - y;
            case Op::Mul: return x * y;
            case Op::Div:
                if (c == 0 || (a == INT64_MIN && c == -1)) fail("rounded math: dividing " + str((long long)a) + " by " + str((long long)c));
                return (uint64_t)(a / c);
            case Op::BitAnd: return x & y;
            case Op::BitOr: return x | y;
            case Op::BitXor: return x ^ y;
            case Op::Shl: return x << (y & 63);
            case Op::Shr: return x >> (y & 63);
            case Op::Eq: return a == c;
            case Op::Ne: return a != c;
            case Op::Lt: return a < c;
            case Op::Le: return a <= c;
            case Op::Gt: return a > c;
            case Op::Ge: return a >= c;
            default: break;
            }
        } else {
            switch (expr.op) {
            case Op::Eq: return x == y;
            case Op::Ne: return x != y;
            case Op::And: return x & y;
            case Op::Or: return x | y;
            default: break;
            }
        }
        AZORA_UNREACHABLE();
    }

    /** Runs [stmts]; true when one returned, its values in [results]. */
    bool run(const std::vector<Stmt*>& stmts, uint64_t* slots, uint64_t* results) const {
        for (const Stmt* stmt : stmts) {
            switch (stmt->kind) {
            case StmtKind::Assign: {
                std::array<uint64_t, kMaxValues> out;
                values(stmt->values, slots, out.data());
                for (size_t i = 0; i < stmt->targets.size(); i++) slots[stmt->targets[i]] = out[i];
                break;
            }
            case StmtKind::If:
                if (eval(*stmt->cond, slots)) {
                    if (run(stmt->body, slots, results)) return true;
                } else if (run(stmt->otherwise, slots, results)) {
                    return true;
                }
                break;
            case StmtKind::While:
                while (eval(*stmt->cond, slots)) {
                    if (run(stmt->body, slots, results)) return true;
                }
                break;
            case StmtKind::Return:
                values(stmt->values, slots, results);
                return true;
            }
        }
        return false;
    }
};

// -- What a set of routines needs ---------------------------------------------------------------

struct Reach {
    std::vector<int> funcs;
    std::vector<int> tables;
};

Reach reach(const std::vector<Function>& used) {
    const Program& p = program();
    std::set<int> funcs;
    std::vector<int> pending;
    for (Function function : used) pending.push_back(functionIndex(function));
    while (!pending.empty()) {
        int index = pending.back();
        pending.pop_back();
        if (!funcs.insert(index).second) continue;
        for (int callee : p.funcs[index].calls) pending.push_back(callee);
    }
    std::set<int> tables;
    for (int index : funcs) tables.insert(p.funcs[index].tables.begin(), p.funcs[index].tables.end());
    return Reach{std::vector<int>(funcs.begin(), funcs.end()), std::vector<int>(tables.begin(), tables.end())};
}

// -- WebAssembly --------------------------------------------------------------------------------

const char* watType(Type type) { return type == Type::F64 ? "f64" : type == Type::I64 ? "i64" : "i32"; }

std::string watFloat(uint64_t bits) {
    double value = std::bit_cast<double>(bits);
    if (std::isnan(value)) return std::signbit(value) ? "-nan" : "nan";
    if (std::isinf(value)) return value < 0 ? "-inf" : "inf";
    char buffer[64];
    auto written = std::to_chars(buffer, buffer + sizeof buffer, value);
    return std::string(buffer, written.ptr);
}

class WatWriter {
public:
    WatWriter(const Program& program, const std::map<int, int32_t>& tableAddress)
        : p_(program), tableAddress_(tableAddress) {}

    std::string function(int index) {
        const Func& func = p_.funcs[index];
        func_ = &func;
        out_.clear();
        out_ += "  (func $rm." + func.name;
        for (size_t i = 0; i < func.params.size(); i++) out_ += " (param $" + func.slotNames[i] + " " + watType(func.params[i]) + ")";
        out_ += " (result";
        for (Type t : func.results) out_ += std::string(" ") + watType(t);
        out_ += ")\n";
        for (size_t i = func.params.size(); i < func.slotTypes.size(); i++) {
            out_ += "    (local $" + func.slotNames[i] + " " + watType(func.slotTypes[i]) + ")\n";
        }
        stmts(func.body);
        line("unreachable");
        out_ += "  )\n";
        return out_;
    }

private:
    const Program& p_;
    const std::map<int, int32_t>& tableAddress_;
    const Func* func_ = nullptr;
    std::string out_;
    int labels_ = 0;

    void line(const std::string& text) { out_ += "    " + text + "\n"; }

    void stmts(const std::vector<Stmt*>& list) {
        for (const Stmt* stmt : list) {
            switch (stmt->kind) {
            case StmtKind::Assign:
                for (const Expr* value : stmt->values) expr(*value);
                for (size_t i = stmt->targets.size(); i-- > 0;) line("local.set $" + func_->slotNames[stmt->targets[i]]);
                break;
            case StmtKind::If:
                expr(*stmt->cond);
                line("if");
                stmts(stmt->body);
                if (!stmt->otherwise.empty()) {
                    line("else");
                    stmts(stmt->otherwise);
                }
                line("end");
                break;
            case StmtKind::While: {
                std::string n = str(labels_++);
                line("block $done" + n);
                line("loop $again" + n);
                expr(*stmt->cond);
                line("i32.eqz");
                line("br_if $done" + n);
                stmts(stmt->body);
                line("br $again" + n);
                line("end");
                line("end");
                break;
            }
            case StmtKind::Return:
                for (const Expr* value : stmt->values) expr(*value);
                line("return");
                break;
            }
        }
    }

    void expr(const Expr& e) {
        switch (e.kind) {
        case ExprKind::Literal:
            if (e.type == Type::F64) line("f64.const " + watFloat(e.bits));
            else if (e.type == Type::I64) line("i64.const " + str((long long)(int64_t)e.bits));
            else line("i32.const " + str((int)e.bits));
            return;
        case ExprKind::Local:
            line("local.get $" + func_->slotNames[e.index]);
            return;
        case ExprKind::Neg:
            if (e.type == Type::F64) {
                expr(*e.args[0]);
                line("f64.neg");
            } else {
                line("i64.const 0");
                expr(*e.args[0]);
                line("i64.sub");
            }
            return;
        case ExprKind::Not:
            expr(*e.args[0]);
            line("i32.eqz");
            return;
        case ExprKind::Binary:
            expr(*e.args[0]);
            expr(*e.args[1]);
            line(binary(e.op, e.args[0]->type));
            return;
        case ExprKind::Builtin:
            switch (e.builtin) {
            case Builtin::Abs: expr(*e.args[0]); line("f64.abs"); return;
            case Builtin::Bits: expr(*e.args[0]); line("i64.reinterpret_f64"); return;
            case Builtin::FromBits: expr(*e.args[0]); line("f64.reinterpret_i64"); return;
            case Builtin::Int: expr(*e.args[0]); line("i64.trunc_f64_s"); return;
            case Builtin::Float: expr(*e.args[0]); line("f64.convert_i64_s"); return;
            case Builtin::Sqrt: expr(*e.args[0]); line("f64.sqrt"); return;
            case Builtin::Select:
                expr(*e.args[1]);
                expr(*e.args[2]);
                expr(*e.args[0]);
                line("select");
                return;
            }
            AZORA_UNREACHABLE();
        case ExprKind::Index:
            expr(*e.args[0]);
            line("i32.wrap_i64");
            line("i32.const 3");
            line("i32.shl");
            line(std::string(e.type == Type::F64 ? "f64.load" : "i64.load") + " offset=" + str(tableAddress_.at(e.index)));
            return;
        case ExprKind::Call:
            for (const Expr* arg : e.args) expr(*arg);
            line("call $rm." + p_.funcs[e.index].name);
            return;
        }
    }

    static std::string binary(Op op, Type t) {
        if (t == Type::F64) {
            switch (op) {
            case Op::Add: return "f64.add";
            case Op::Sub: return "f64.sub";
            case Op::Mul: return "f64.mul";
            case Op::Div: return "f64.div";
            case Op::Eq: return "f64.eq";
            case Op::Ne: return "f64.ne";
            case Op::Lt: return "f64.lt";
            case Op::Le: return "f64.le";
            case Op::Gt: return "f64.gt";
            case Op::Ge: return "f64.ge";
            default: break;
            }
        } else if (t == Type::I64) {
            switch (op) {
            case Op::Add: return "i64.add";
            case Op::Sub: return "i64.sub";
            case Op::Mul: return "i64.mul";
            case Op::Div: return "i64.div_s";
            case Op::BitAnd: return "i64.and";
            case Op::BitOr: return "i64.or";
            case Op::BitXor: return "i64.xor";
            case Op::Shl: return "i64.shl";
            case Op::Shr: return "i64.shr_u";
            case Op::Eq: return "i64.eq";
            case Op::Ne: return "i64.ne";
            case Op::Lt: return "i64.lt_s";
            case Op::Le: return "i64.le_s";
            case Op::Gt: return "i64.gt_s";
            case Op::Ge: return "i64.ge_s";
            default: break;
            }
        } else {
            switch (op) {
            case Op::Eq: return "i32.eq";
            case Op::Ne: return "i32.ne";
            case Op::And: return "i32.and";
            case Op::Or: return "i32.or";
            default: break;
            }
        }
        AZORA_UNREACHABLE();
    }
};

// -- LLVM IR ------------------------------------------------------------------------------------

const char* llType(Type type) { return type == Type::F64 ? "double" : type == Type::I64 ? "i64" : "i1"; }

std::string llLiteral(const Expr& e) {
    if (e.type == Type::F64) {
        static const char digits[] = "0123456789ABCDEF";
        std::string text = "0x";
        for (int shift = 60; shift >= 0; shift -= 4) text += digits[(e.bits >> shift) & 15];
        return text;
    }
    if (e.type == Type::I64) return str((long long)(int64_t)e.bits);
    return e.bits ? "true" : "false";
}

std::string llResultType(const Func& func) {
    if (func.results.size() == 1) return llType(func.results[0]);
    std::string text = "{ ";
    for (size_t i = 0; i < func.results.size(); i++) text += std::string(i ? ", " : "") + llType(func.results[i]);
    return text + " }";
}

std::string llTableType(const Table& table) {
    return "[" + str((int)table.values.size()) + " x " + llType(table.type) + "]";
}

class LlvmWriter {
public:
    explicit LlvmWriter(const Program& program) : p_(program) {}

    std::string function(int index) {
        const Func& func = p_.funcs[index];
        func_ = &func;
        out_.clear();
        temps_ = 0;
        labels_ = 0;
        std::string params;
        for (size_t i = 0; i < func.params.size(); i++) {
            params += std::string(i ? ", " : "") + llType(func.params[i]) + " %p." + func.slotNames[i];
        }
        out_ += "define internal " + llResultType(func) + " @rm." + func.name + "(" + params + ")" +
                (func.isInline ? " alwaysinline" : "") + " {\n";
        out_ += "entry:\n";
        for (size_t i = 0; i < func.slotTypes.size(); i++) {
            line(slot(i) + " = alloca " + llType(func.slotTypes[i]));
        }
        for (size_t i = 0; i < func.params.size(); i++) {
            std::string t = llType(func.params[i]);
            line("store " + t + " %p." + func.slotNames[i] + ", " + t + "* " + slot(i));
        }
        stmts(func.body);
        line("unreachable");
        out_ += "}\n";
        return out_;
    }

private:
    const Program& p_;
    const Func* func_ = nullptr;
    std::string out_;
    int temps_ = 0;
    int labels_ = 0;

    void line(const std::string& text) { out_ += "  " + text + "\n"; }
    std::string slot(size_t i) const { return "%s." + func_->slotNames[i]; }
    std::string temp() { return "%t" + str(temps_++); }
    std::string label() { return "L" + str(labels_++); }
    void start(const std::string& name) { out_ += name + ":\n"; }

    std::string emit(const std::string& text) {
        std::string t = temp();
        line(t + " = " + text);
        return t;
    }

    void stmts(const std::vector<Stmt*>& list) {
        for (const Stmt* stmt : list) {
            switch (stmt->kind) {
            case StmtKind::Assign: {
                std::vector<std::pair<std::string, Type>> values = valueList(stmt->values);
                for (size_t i = 0; i < stmt->targets.size(); i++) {
                    std::string t = llType(values[i].second);
                    line("store " + t + " " + values[i].first + ", " + t + "* " + slot(stmt->targets[i]));
                }
                break;
            }
            case StmtKind::If: {
                std::string cond = expr(*stmt->cond);
                std::string then = label(), otherwise = label(), done = label();
                line("br i1 " + cond + ", label %" + then + ", label %" + otherwise);
                start(then);
                stmts(stmt->body);
                line("br label %" + done);
                start(otherwise);
                stmts(stmt->otherwise);
                line("br label %" + done);
                start(done);
                break;
            }
            case StmtKind::While: {
                std::string head = label(), body = label(), done = label();
                line("br label %" + head);
                start(head);
                std::string cond = expr(*stmt->cond);
                line("br i1 " + cond + ", label %" + body + ", label %" + done);
                start(body);
                stmts(stmt->body);
                line("br label %" + head);
                start(done);
                break;
            }
            case StmtKind::Return: {
                std::vector<std::pair<std::string, Type>> values = valueList(stmt->values);
                if (values.size() == 1) {
                    line("ret " + std::string(llType(values[0].second)) + " " + values[0].first);
                } else {
                    std::string type = llResultType(*func_);
                    std::string aggregate = "undef";
                    for (size_t i = 0; i < values.size(); i++) {
                        aggregate = emit("insertvalue " + type + " " + aggregate + ", " + llType(values[i].second) + " " +
                                         values[i].first + ", " + str((int)i));
                    }
                    line("ret " + type + " " + aggregate);
                }
                // what follows a return is unreachable, but still needs a block
                start(label());
                break;
            }
            }
        }
    }

    std::vector<std::pair<std::string, Type>> valueList(const std::vector<Expr*>& values) {
        std::vector<std::pair<std::string, Type>> out;
        for (const Expr* value : values) {
            if (value->kind == ExprKind::Call && p_.funcs[value->index].results.size() > 1) {
                const Func& callee = p_.funcs[value->index];
                std::string aggregate = callResult(*value);
                for (size_t i = 0; i < callee.results.size(); i++) {
                    out.emplace_back(emit("extractvalue " + llResultType(callee) + " " + aggregate + ", " + str((int)i)),
                                     callee.results[i]);
                }
            } else {
                out.emplace_back(expr(*value), value->type);
            }
        }
        return out;
    }

    std::string callResult(const Expr& e) {
        const Func& callee = p_.funcs[e.index];
        std::vector<std::pair<std::string, Type>> args = valueList(e.args);
        std::string list;
        for (size_t i = 0; i < args.size(); i++) list += std::string(i ? ", " : "") + llType(args[i].second) + " " + args[i].first;
        return emit("call " + llResultType(callee) + " @rm." + callee.name + "(" + list + ")");
    }

    std::string expr(const Expr& e) {
        switch (e.kind) {
        case ExprKind::Literal:
            return llLiteral(e);
        case ExprKind::Local: {
            std::string t = llType(e.type);
            return emit("load " + t + ", " + t + "* " + slot(e.index));
        }
        case ExprKind::Neg: {
            std::string v = expr(*e.args[0]);
            return e.type == Type::F64 ? emit("fneg double " + v) : emit("sub i64 0, " + v);
        }
        case ExprKind::Not:
            return emit("xor i1 " + expr(*e.args[0]) + ", true");
        case ExprKind::Binary: {
            std::string a = expr(*e.args[0]);
            std::string b = expr(*e.args[1]);
            Type t = e.args[0]->type;
            return emit(binary(e.op, t) + " " + llType(t) + " " + a + ", " + b);
        }
        case ExprKind::Builtin: {
            if (e.builtin == Builtin::Select) {
                std::string c = expr(*e.args[0]);
                std::string a = expr(*e.args[1]);
                std::string b = expr(*e.args[2]);
                std::string t = llType(e.type);
                return emit("select i1 " + c + ", " + t + " " + a + ", " + t + " " + b);
            }
            std::string v = expr(*e.args[0]);
            switch (e.builtin) {
            case Builtin::Abs: {
                std::string asInt = emit("bitcast double " + v + " to i64");
                std::string cleared = emit("and i64 " + asInt + ", 9223372036854775807");
                return emit("bitcast i64 " + cleared + " to double");
            }
            case Builtin::Bits: return emit("bitcast double " + v + " to i64");
            case Builtin::FromBits: return emit("bitcast i64 " + v + " to double");
            case Builtin::Int: return emit("fptosi double " + v + " to i64");
            case Builtin::Float: return emit("sitofp i64 " + v + " to double");
            case Builtin::Sqrt: return emit("call double @llvm.sqrt.f64(double " + v + ")");
            case Builtin::Select: break;
            }
            AZORA_UNREACHABLE();
        }
        case ExprKind::Index: {
            const Table& table = p_.tables[e.index];
            std::string i = expr(*e.args[0]);
            std::string tt = llTableType(table);
            std::string t = llType(table.type);
            std::string at = emit("getelementptr inbounds " + tt + ", " + tt + "* @rm." + table.name + ", i64 0, i64 " + i);
            return emit("load " + t + ", " + t + "* " + at);
        }
        case ExprKind::Call:
            return callResult(e);
        }
        AZORA_UNREACHABLE();
    }

    static std::string binary(Op op, Type t) {
        if (t == Type::F64) {
            switch (op) {
            case Op::Add: return "fadd";
            case Op::Sub: return "fsub";
            case Op::Mul: return "fmul";
            case Op::Div: return "fdiv";
            case Op::Eq: return "fcmp oeq";
            case Op::Ne: return "fcmp une";
            case Op::Lt: return "fcmp olt";
            case Op::Le: return "fcmp ole";
            case Op::Gt: return "fcmp ogt";
            case Op::Ge: return "fcmp oge";
            default: break;
            }
        } else if (t == Type::I64) {
            switch (op) {
            case Op::Add: return "add";
            case Op::Sub: return "sub";
            case Op::Mul: return "mul";
            case Op::Div: return "sdiv";
            case Op::BitAnd: return "and";
            case Op::BitOr: return "or";
            case Op::BitXor: return "xor";
            case Op::Shl: return "shl";
            case Op::Shr: return "lshr";
            case Op::Eq: return "icmp eq";
            case Op::Ne: return "icmp ne";
            case Op::Lt: return "icmp slt";
            case Op::Le: return "icmp sle";
            case Op::Gt: return "icmp sgt";
            case Op::Ge: return "icmp sge";
            default: break;
            }
        } else {
            switch (op) {
            case Op::Eq: return "icmp eq";
            case Op::Ne: return "icmp ne";
            case Op::And: return "and";
            case Op::Or: return "or";
            default: break;
            }
        }
        AZORA_UNREACHABLE();
    }
};

}  // namespace

std::optional<Function> named(std::string_view name) {
    if (name == "powr") return Function::Pow;
    for (Function function : kFunctions) {
        if (name == nameOf(function)) return function;
    }
    return std::nullopt;
}

int arity(Function function) {
    return function == Function::Pow || function == Function::Atan2 || function == Function::Hypot ? 2 : 1;
}

const char* nameOf(Function function) {
    switch (function) {
    case Function::Sin: return "sin";
    case Function::Cos: return "cos";
    case Function::Tan: return "tan";
    case Function::Asin: return "asin";
    case Function::Acos: return "acos";
    case Function::Atan: return "atan";
    case Function::Atan2: return "atan2";
    case Function::Sinh: return "sinh";
    case Function::Cosh: return "cosh";
    case Function::Tanh: return "tanh";
    case Function::Exp: return "exp";
    case Function::Exp2: return "exp2";
    case Function::Log: return "log";
    case Function::Log2: return "log2";
    case Function::Log10: return "log10";
    case Function::Pow: return "pow";
    case Function::Cbrt: return "cbrt";
    case Function::Hypot: return "hypot";
    }
    AZORA_UNREACHABLE();
}

double evaluate(Function function, double x, double y) {
    static const Evaluator evaluator(program());
    uint64_t args[2] = {std::bit_cast<uint64_t>(x), std::bit_cast<uint64_t>(y)};
    uint64_t result[kMaxValues] = {};
    evaluator.call(functionIndex(function), args, result);
    return std::bit_cast<double>(result[0]);
}

WasmRuntime wasmRuntime(const std::vector<Function>& used, int32_t address) {
    const Program& p = program();
    Reach needed = reach(used);
    WasmRuntime runtime;
    std::map<int, int32_t> tableAddress;
    std::string bytes;
    static const char digits[] = "0123456789abcdef";
    for (int index : needed.tables) {
        tableAddress[index] = address + runtime.size;
        for (uint64_t value : p.tables[index].values) {
            for (int i = 0; i < 8; i++) {
                uint8_t byte = (uint8_t)(value >> (8 * i));
                bytes += '\\';
                bytes += digits[byte >> 4];
                bytes += digits[byte & 15];
            }
            runtime.size += 8;
        }
    }
    if (runtime.size > 0) runtime.data = "  (data (i32.const " + str(address) + ") \"" + bytes + "\")\n";
    WatWriter writer(p, tableAddress);
    for (int index : needed.funcs) runtime.functions += writer.function(index);
    return runtime;
}

std::string llvmRuntime(const std::vector<Function>& used) {
    const Program& p = program();
    Reach needed = reach(used);
    std::string out;
    for (int index : needed.tables) {
        const Table& table = p.tables[index];
        out += "@rm." + table.name + " = private unnamed_addr constant " + llTableType(table) + " [";
        for (size_t i = 0; i < table.values.size(); i++) {
            Expr value;
            value.type = table.type;
            value.bits = table.values[i];
            out += std::string(i ? ", " : "") + llType(table.type) + " " + llLiteral(value);
        }
        out += "], align 8\n";
    }
    LlvmWriter writer(p);
    for (int index : needed.funcs) out += writer.function(index);
    return out;
}

std::vector<std::string> llvmDeclarations(const std::vector<Function>& used) {
    const Program& p = program();
    for (int index : reach(used).funcs) {
        if (p.funcs[index].sqrt) return {"declare double @llvm.sqrt.f64(double)"};
    }
    return {};
}

}  // namespace RoundedMath
}  // namespace azora
