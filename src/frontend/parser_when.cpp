// Parser: statement `when`, header helpers, top-level
// inline assert/trace, and module headers.
#include "frontend/parser.h"

#include "base/collections.h"
#include "base/failure.h"
#include "base/text.h"

namespace azora {

/** `when scrutinee { patterns { body } ... else { body } }`, where a body of one statement is written `patterns then statement`. */
Stmt Parser::parseWhen() {
    Token start = peek();
    WhenHead head = parseWhenHead();
    WhenParts<std::vector<Stmt>> parts =
        parseWhenBranches<std::vector<Stmt>>(head.scrutinee, [&] { return parseWhenStatementBody(); });
    consumeNewline();
    return whenStatement(head, parts, start);
}

/**
 * Parses an expression in a control-flow *header*, where the `{` that
 * follows opens the construct's body rather than a trailing lambda. Restores
 * the previous value rather than forcing `true`.
 */
Expr Parser::withoutTrailingLambda(const std::function<Expr()>& parse) {
    bool saved = allowTrailingLambda;
    allowTrailingLambda = false;
    Finally restore{[&] { allowTrailingLambda = saved; }};
    return parse();
}

/** withoutTrailingLambda for a header that parses several things. */
void Parser::withoutTrailingLambdaRun(const std::function<void()>& parse) {
    bool saved = allowTrailingLambda;
    allowTrailingLambda = false;
    Finally restore{[&] { allowTrailingLambda = saved; }};
    parse();
}

/** Delimiters inside a header keep lambda bodies separate from its own body. */
std::vector<Expr> Parser::withinExpressionDelimiter(const std::function<std::vector<Expr>()>& parse) {
    bool saved = allowTrailingLambda;
    allowTrailingLambda = true;
    Finally restore{[&] { allowTrailingLambda = saved; }};
    return parse();
}

Parser::WhenHead Parser::parseWhenHead() {
    consume(TokenType::WHEN, "Expected 'when'");
    // `when { condition then value ... }` is the guard form, with `true` as its
    // implicit subject.
    if (check(TokenType::L_BRACE)) {
        Token at = peek();
        return WhenHead{make(arena, ExprBoolLiteral{true, at.line, at.column, 0}), true};
    }
    // A branch's `{` must not be mistaken for a trailing lambda on a scrutinee
    // that ends in a call.
    Expr subject = withoutTrailingLambda([&] { return parseExpr(); });
    // `when true { condition then value ... }` asks the same.
    const ExprBoolLiteral* literal = as<ExprBoolLiteral>(subject);
    return WhenHead{subject, literal && literal->value};
}

/**
 * Reads what stands between a branch's condition and its body: `then` before a value, nothing before a block. After `else`
 * there is nothing before either.
 */
void Parser::openWhenBranch(bool isElse) {
    std::string form = isElse ? "the last branch of a 'when' is written 'else value' or 'else { … }'"
                              : "a 'when' branch is written 'condition then value' or 'condition { … }'";
    if (check(TokenType::ARROW) || check(TokenType::FAT_ARROW)) {
        fail(form + ", without '" + peek().lexeme + "' at line " + str(peek().line));
    }
    if (isElse && check(TokenType::THEN)) fail(form + ", without 'then' at line " + str(peek().line));
    allowTrailingLambda = true;
    branchBodyStart = -1;
    if (check(TokenType::L_BRACE)) return;
    if (!isElse) {
        int32_t line = peek().line;
        consume(TokenType::THEN, "Expected 'then' or '{' after a 'when' condition");
        skipNewlines();
        if (check(TokenType::L_BRACE)) {
            fail("a 'when' branch with a block is written 'condition { … }', without 'then' at line " + str(line));
        }
        branchBodyStart = current;
    }
    skipNewlines();
}

/** Ends a branch that another may follow. */
void Parser::closeWhenBranch() {
    if (branchBodyStart < 0 && check(TokenType::THEN)) {
        fail("the '{' after a 'when' condition opens the branch's block: put a condition that ends in a lambda in "
             "parentheses, at line " + str(peek().line));
    }
    branchBodyStart = -1;
    skipNewlines();
}

/** Ends the last branch: nothing follows `else`. */
void Parser::closeWhenBranches() {
    skipNewlines();
    if (check(TokenType::ELSE)) {
        fail("an 'else' that opens a line in a 'when' belongs to the 'when', which has another at line " + str(peek().line) +
             ": put an 'if' that has its own in braces");
    }
    if (!check(TokenType::R_BRACE)) fail("'else' is the last branch of a 'when', and another follows it at line " + str(peek().line));
}

/** Whether [index] is in the `when` around the branch body being read, and not in brackets that body opened. */
bool Parser::isDirectlyInWhen(int32_t index) {
    if (branchBodyStart < 0) return false;
    int32_t closed = 0;
    for (int32_t i = index - 1; i >= branchBodyStart; i--) {
        switch (tokens[(size_t)i].type) {
            case TokenType::R_BRACE: case TokenType::R_PAREN: case TokenType::R_BRACKET:
                closed++;
                break;
            case TokenType::L_BRACE: case TokenType::L_PAREN: case TokenType::L_BRACKET:
                if (closed-- == 0) return false;
                break;
            default:
                break;
        }
    }
    return true;
}

/** Whether an `else` is here that is the last branch of the `when` around it: one that opens a line of it. */
bool Parser::isElseOfWhen() {
    return check(TokenType::ELSE) && typeIs(current - 1, TokenType::NEWLINE) && isDirectlyInWhen(current);
}

/** Consumes the `else` that a value written with `if` or `for` needs. */
void Parser::consumeValueElse(const std::string& message) {
    if (isElseOfWhen()) {
        fail(message + "; an 'else' that opens a line in a 'when' belongs to the 'when', so write this one before the line ends, at line " +
             str(peek().line));
    }
    consume(TokenType::ELSE, message);
}

/** A statement-form branch body: `{ statements }`, or one statement. */
std::vector<Stmt> Parser::parseWhenStatementBody() {
    if (!check(TokenType::L_BRACE)) return parseStmts();
    advance();  // '{'
    skipNewlines();
    std::vector<Stmt> body = parseBlock();
    consume(TokenType::R_BRACE, "Expected '}'");
    return body;
}

/** The branches of a statement-shaped `when`, in AST form. */
std::vector<WhenBranch> Parser::whenBranches(const WhenParts<std::vector<Stmt>>& parts, const Token& start) {
    std::vector<WhenBranch> out;
    for (size_t i = 0; i < parts.patterns.size(); i++) {
        out.push_back(WhenBranch{parts.patterns[i], parts.bodies[i], start.line, start.column});
    }
    return out;
}

/**
 * Parses one `when` pattern. `is Type` becomes an IsCheck against the
 * [scrutinee]; anything else is a normal expression pattern.
 */
Expr Parser::parseWhenPattern(const Expr& scrutinee) {
    if (check(TokenType::IS)) {
        Token at = advance();  // 'is'
        std::string name = parseQualifiedTypeName("Expected type name after 'is'");
        ExprIsCheck isCheck;
        isCheck.expr = scrutinee;
        isCheck.typeName = name;
        isCheck.line = at.line;
        isCheck.column = at.column;
        isCheck.length = u16len(at.lexeme);
        return make(arena, isCheck);
    }
    return parseExpr();
}

TopLevelInlineAssert* Parser::parseTopLevelInlineAssert() {
    Token start = peek();
    consume(TokenType::INLINE, "Expected 'inline'");
    consume(TokenType::ASSERT, "Expected 'assert'");
    bool savedTrailing = allowTrailingLambda;
    allowTrailingLambda = false;
    Expr condition;
    {
        Finally restore{[&] { allowTrailingLambda = savedTrailing; }};
        condition = parseExpr();
    }
    consume(TokenType::PANIC, "Expected 'panic' after inline assert condition");
    skipNewlines();
    Expr message = parseExpr();
    consumeNewline();
    return make(arena, TopLevelInlineAssert{condition, message, start.line, start.column});
}

TopLevelInlineTrace* Parser::parseTopLevelInlineTrace() {
    Token start = peek();
    consume(TokenType::INLINE, "Expected 'inline'");
    consume(TokenType::TRACE, "Expected 'trace'");
    TracePayload payload = parseTracePayload(start, true);
    consumeNewline();
    return make(arena, TopLevelInlineTrace{payload.message, start.line, start.column, payload.level});
}

/** True when [index] holds a `module` that opens a module declaration. */
bool Parser::isModuleWordAt(int32_t index) {
    if (!typeIs(index, TokenType::MODULE)) return false;
    return typeIs(index + 1, TokenType::IDENTIFIER);
}

/**
 * True when a module header begins here: an optional `exposed`, an optional
 * `confined`, then `module`.
 */
bool Parser::isModuleHeaderAhead() {
    int32_t i = current;
    if (typeIs(i, TokenType::EXPOSED)) i++;
    // `exposed if COND \n module …` - the newline before `module` is mandatory.
    if (typeIs(i, TokenType::IF)) {
        int32_t j = i + 1;
        while (j < (int32_t)tokens.size() && tokens[(size_t)j].type != TokenType::NEWLINE) j++;
        // exactly one newline, then `module`
        return typeIs(j, TokenType::NEWLINE) && isModuleWordAt(j + 1);
    }
    if (typeIs(i, TokenType::CONFINED)) i++;
    return isModuleWordAt(i);
}

std::string Parser::parseModule() {
    consume(TokenType::MODULE, "Expected 'module'");
    // Qualified names are allowed: `module std.math`.
    std::string name = consumeIdentifierLike("Expected module name");
    while (match(TokenType::DOT)) {
        name += ".";
        name += consumeIdentifierLike("Expected name after '.' in module");
    }
    consumeNewline();
    return name;
}

}  // namespace azora
