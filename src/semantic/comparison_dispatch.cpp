// How a comparison is dispatched (see comparison_dispatch.h).
#include "semantic/comparison_dispatch.h"

namespace azora {

std::optional<LiteralOperand> literalOperandOf(const Expr& expr) {
    switch (expr.kind()) {
        case ExprKind::IntLiteral: return LiteralOperand::INTEGER;
        case ExprKind::DoubleLiteral: return LiteralOperand::REAL;
        case ExprKind::Grouping: return literalOperandOf(cast<ExprGrouping>(expr).expr);
        case ExprKind::Unary: {
            const ExprUnary& unary = cast<ExprUnary>(expr);
            if (unary.op == TokenType::MINUS || unary.op == TokenType::PLUS) return literalOperandOf(unary.operand);
            return std::nullopt;
        }
        default: return std::nullopt;
    }
}

namespace {

/** The `Compare`/`PartialCompare` property that answers [op]. */
std::optional<std::string> relationalPredicate(TokenType op) {
    switch (op) {
        case TokenType::LESS: return "isLess";
        case TokenType::LESS_EQUAL: return "isLessOrEqual";
        case TokenType::GREATER: return "isGreater";
        case TokenType::GREATER_EQUAL: return "isGreaterOrEqual";
        default: return std::nullopt;
    }
}

}  // namespace

std::optional<ComparisonPlan> comparisonPlan(TokenType op, const std::string& typeName, const std::optional<std::string>& operandKey,
                                             const SymbolTable& table, const std::optional<LiteralOperand>& literal) {
    if (std::optional<std::string> member = operOverloadMemberName(op)) {
        if (std::optional<std::string> direct = table.lookupOperator(typeName, *member, operandKey, literal)) {
            return ComparisonPlan{ComparisonPlan::Kind::Direct, *direct, ""};
        }
    }
    // `!=` from `==`.
    if (op == TokenType::BANG_EQUAL) {
        std::optional<std::string> eq = table.lookupOperator(typeName, "oper==", operandKey);
        if (!eq) return std::nullopt;
        return ComparisonPlan{ComparisonPlan::Kind::NegatedEquals, *eq, ""};
    }
    // `<`, `<=`, `>`, `>=` from `<=>`.
    std::optional<std::string> predicate = relationalPredicate(op);
    if (!predicate) return std::nullopt;
    std::optional<std::string> spaceship = table.lookupOperator(typeName, "oper<=>", operandKey);
    if (!spaceship) return std::nullopt;
    return ComparisonPlan{ComparisonPlan::Kind::Spaceship, *spaceship, *predicate};
}

std::optional<std::string> unaryOverloadName(TokenType op) {
    switch (op) {
        case TokenType::PLUS: return "oper+";
        case TokenType::MINUS: return "oper-";
        case TokenType::BANG: return "oper!";
        case TokenType::TILDE: return "oper~";
        default: return std::nullopt;
    }
}

std::optional<std::string> operOverloadMemberName(TokenType op) {
    switch (op) {
        case TokenType::PLUS: return "oper+";
        case TokenType::MINUS: return "oper-";
        case TokenType::STAR: return "oper*";
        case TokenType::SLASH: return "oper/";
        case TokenType::PERCENT: return "oper%";
        case TokenType::EQUAL_EQUAL: return "oper==";
        case TokenType::BANG_EQUAL: return "oper!=";
        case TokenType::LESS: return "oper<";
        case TokenType::LESS_EQUAL: return "oper<=";
        case TokenType::GREATER: return "oper>";
        case TokenType::GREATER_EQUAL: return "oper>=";
        case TokenType::SPACESHIP: return "oper<=>";
        case TokenType::TILDE: return "oper~";
        case TokenType::AMP: return "oper&";
        case TokenType::PIPE: return "oper|";
        case TokenType::CARET: return "oper^";
        case TokenType::SHIFT_LEFT: return "oper<<";
        case TokenType::SHIFT_RIGHT: return "oper>>";
        case TokenType::SHIFT_RIGHT_UNSIGNED: return "oper>>>";
        default: return std::nullopt;
    }
}

}  // namespace azora
