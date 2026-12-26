// The direct comparison whose operands a failed runtime assertion can show.
#pragma once

#include "frontend/ast.h"

namespace azora {

struct AssertionComparison {
    Expr expression;
    std::string op;
};

inline AssertionComparison assertionComparison(Expr condition) {
    while (const auto* group = as<ExprGrouping>(condition)) condition = group->expr;
    if (const auto* binary = as<ExprBinary>(condition)) {
        switch (binary->op) {
            case TokenType::EQUAL_EQUAL: return {condition, "=="};
            case TokenType::BANG_EQUAL: return {condition, "!="};
            case TokenType::LESS: return {condition, "<"};
            case TokenType::LESS_EQUAL: return {condition, "<="};
            case TokenType::GREATER: return {condition, ">"};
            case TokenType::GREATER_EQUAL: return {condition, ">="};
            default: break;
        }
    }
    return {};
}

}  // namespace azora
