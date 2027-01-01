// TypeResolver: : integer literal
// ranges, literal arithmetic and its widths, `exchange`, write targets and
// value mutability, unions.
#include "semantic/type_resolver.h"

#include "base/collections.h"
#include "base/failure.h"
#include "base/text.h"
#include "frontend/ast_util.h"

#include <algorithm>

namespace azora {

namespace {

bool isLiteralArithmeticOp(TokenType op) {
    switch (op) {
        case TokenType::PLUS:
        case TokenType::MINUS:
        case TokenType::STAR:
        case TokenType::SLASH:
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

bool isRealArithmeticOp(TokenType op) {
    return op == TokenType::PLUS || op == TokenType::MINUS || op == TokenType::STAR || op == TokenType::SLASH || op == TokenType::PERCENT;
}

}  // namespace

void TypeResolver::checkIntegerLiteral(const Expr& expr, const IrType& type) {
    const IrTypeInteger* integer = irAs<IrTypeInteger>(type);
    if (!integer) return;
    if (isLiteralArithmetic(expr)) {
        for (const Expr& leaf : literalLeaves(expr)) checkIntegerLiteral(leaf, type);
        return;
    }
    std::optional<std::string> text = integerLiteralText(expr);
    if (!text) return;
    bool negative = startsWith(*text, "-");
    std::string magnitude = startsWith(*text, "-") ? text->substr(1) : *text;
    size_t firstNonZero = magnitude.find_first_not_of('0');
    magnitude = firstNonZero == std::string::npos ? std::string("0") : magnitude.substr(firstNonZero);
    // Compare decimal digits, not the truncated Long carried beside a wide
    // literal. This also checks the full ULong/Cent/UCent ranges.
    std::string power = "1";
    int32_t doublings = integer->bits - (integer->isSigned ? 1 : 0);
    for (int32_t step = 0; step < doublings; step++) {
        std::string reversed(power.rbegin(), power.rend());
        std::string doubledDigits;
        int carry = 0;
        for (char c : reversed) {
            int doubled = (c - '0') * 2 + carry;
            carry = doubled / 10;
            doubledDigits += (char)('0' + doubled % 10);
        }
        if (carry != 0) doubledDigits += str(carry);
        power.assign(doubledDigits.rbegin(), doubledDigits.rend());
    }
    bool upperExclusive;
    if (integer->isSigned && negative) {
        // Negative signed values also include -2^(width-1).
        upperExclusive = magnitude.size() < power.size() || (magnitude.size() == power.size() && magnitude <= power);
    } else {
        upperExclusive = magnitude.size() < power.size() || (magnitude.size() == power.size() && magnitude < power);
    }
    if ((!integer->isSigned && negative && magnitude != "0") || !upperExclusive) {
        std::string message = "line " + str(lineOf(expr)) + ": integer literal " + *text + " does not fit " + toString(type);
        if (!contains(errors, message)) errors.push_back(message);
    }
}

std::optional<std::string> TypeResolver::integerLiteralText(const Expr& expr) {
    switch (expr.kind()) {
        case ExprKind::IntLiteral: {
            const ExprIntLiteral& literal = cast<ExprIntLiteral>(expr);
            if (literal.magnitude) return *literal.magnitude;
            if (literal.text) return *literal.text;
            return str(literal.value);
        }
        case ExprKind::Grouping: return integerLiteralText(cast<ExprGrouping>(expr).expr);
        case ExprKind::Unary: {
            const ExprUnary& unary = cast<ExprUnary>(expr);
            if (unary.op == TokenType::MINUS) {
                std::optional<std::string> inner = integerLiteralText(unary.operand);
                if (!inner) return std::nullopt;
                return startsWith(*inner, "-") ? inner->substr(1) : "-" + *inner;
            }
            if (unary.op == TokenType::PLUS) return integerLiteralText(unary.operand);
            return std::nullopt;
        }
        default: return std::nullopt;
    }
}

bool TypeResolver::isUntypedDoubleLiteral(const Expr& expr) {
    switch (expr.kind()) {
        case ExprKind::DoubleLiteral: return true;
        case ExprKind::Grouping: return isUntypedDoubleLiteral(cast<ExprGrouping>(expr).expr);
        // A conditional whose every answer is a literal is a literal too: none
        // of its branches states a width, so the place it lands in does.
        case ExprKind::IfExpr: {
            const ExprIfExpr& branch = cast<ExprIfExpr>(expr);
            return isUntypedDoubleLiteral(branch.thenExpr) && isUntypedDoubleLiteral(branch.elseExpr);
        }
        case ExprKind::Unary: {
            const ExprUnary& unary = cast<ExprUnary>(expr);
            return (unary.op == TokenType::MINUS || unary.op == TokenType::PLUS) && isUntypedDoubleLiteral(unary.operand);
        }
        default: return false;
    }
}

bool TypeResolver::isUntypedIntLiteral(const Expr& expr) {
    if (const ExprIfExpr* branch = as<ExprIfExpr>(expr)) return isUntypedIntLiteral(branch->thenExpr) && isUntypedIntLiteral(branch->elseExpr);
    if (const ExprGrouping* grouping = as<ExprGrouping>(expr)) return isUntypedIntLiteral(grouping->expr);
    if (const LateValue* late = lateValueRead(expr)) {
        return std::all_of(late->given.begin(), late->given.end(), [&](const LateValue::Given& given) { return isUntypedIntLiteral(given.value); });
    }
    return untypedIntLiteral(expr).has_value();
}

std::optional<int64_t> TypeResolver::untypedIntLiteral(const Expr& expr) {
    switch (expr.kind()) {
        case ExprKind::IntLiteral: return cast<ExprIntLiteral>(expr).value;
        case ExprKind::Grouping: return untypedIntLiteral(cast<ExprGrouping>(expr).expr);
        case ExprKind::Unary: {
            const ExprUnary& unary = cast<ExprUnary>(expr);
            if (unary.op == TokenType::MINUS) {
                std::optional<int64_t> inner = untypedIntLiteral(unary.operand);
                if (!inner) return std::nullopt;
                return (int64_t)(0ULL - (uint64_t)*inner);
            }
            if (unary.op == TokenType::PLUS) return untypedIntLiteral(unary.operand);
            return std::nullopt;
        }
        default: return std::nullopt;
    }
}

bool TypeResolver::isLiteralArithmetic(const Expr& expr) {
    switch (expr.kind()) {
        case ExprKind::Grouping: return isLiteralArithmetic(cast<ExprGrouping>(expr).expr);
        case ExprKind::Binary: {
            const ExprBinary& binary = cast<ExprBinary>(expr);
            return isLiteralArithmeticOp(binary.op) && isLiteralOperand(binary.left) && isLiteralOperand(binary.right);
        }
        case ExprKind::Unary: {
            const ExprUnary& unary = cast<ExprUnary>(expr);
            return (unary.op == TokenType::MINUS || unary.op == TokenType::PLUS) && isLiteralArithmetic(unary.operand);
        }
        default: return false;
    }
}

bool TypeResolver::isLiteralOperand(const Expr& expr) { return untypedIntLiteral(expr).has_value() || isLiteralArithmetic(expr); }

bool TypeResolver::isRealLiteralArithmetic(const Expr& expr) {
    switch (expr.kind()) {
        case ExprKind::Grouping: return isRealLiteralArithmetic(cast<ExprGrouping>(expr).expr);
        case ExprKind::Binary: {
            const ExprBinary& binary = cast<ExprBinary>(expr);
            return isRealArithmeticOp(binary.op) && isRealOperand(binary.left) && isRealOperand(binary.right) &&
                   (!untypedIntLiteral(binary.left) || !untypedIntLiteral(binary.right));
        }
        case ExprKind::Unary: {
            const ExprUnary& unary = cast<ExprUnary>(expr);
            return (unary.op == TokenType::MINUS || unary.op == TokenType::PLUS) && isRealLiteralArithmetic(unary.operand);
        }
        default: return false;
    }
}

bool TypeResolver::isRealOperand(const Expr& expr) {
    return isUntypedDoubleLiteral(expr) || untypedIntLiteral(expr).has_value() || isRealLiteralArithmetic(expr);
}

/** Whether [expr], resolved, is real by its literals alone: `0.5`, `1.0 / 3`, `count * 0.5`. */
bool TypeResolver::isUntypedReal(const Expr& expr) {
    if (isUntypedDoubleLiteral(expr) || isRealLiteralArithmetic(expr)) return true;
    switch (expr.kind()) {
        case ExprKind::Grouping: return isUntypedReal(cast<ExprGrouping>(expr).expr);
        case ExprKind::Unary: {
            const ExprUnary& unary = cast<ExprUnary>(expr);
            return (unary.op == TokenType::MINUS || unary.op == TokenType::PLUS) && isUntypedReal(unary.operand);
        }
        // `if first then 0 else count * 0.5` is real, and either answer is read at what the place asks for.
        case ExprKind::IfExpr: {
            const ExprIfExpr& choice = cast<ExprIfExpr>(expr);
            bool first = isUntypedReal(choice.thenExpr), second = isUntypedReal(choice.elseExpr);
            return (first || second) && (first || isUntypedIntLiteral(choice.thenExpr)) && (second || isUntypedIntLiteral(choice.elseExpr));
        }
        case ExprKind::Binary: return realOverWholes.count(nodeId(expr)) > 0;
        case ExprKind::Isolated: {
            const LateValue* late = lateValueRead(expr);
            if (!late) return false;
            bool real = false;
            for (const LateValue::Given& given : late->given) {
                bool fraction = isUntypedReal(given.value);
                if (!fraction && !isUntypedIntLiteral(given.value)) return false;
                real = real || fraction;
            }
            return real;
        }
        default: return false;
    }
}

/** Remembers that the arithmetic [whole], on operands of types [left] and [right], states no width of its own. */
void TypeResolver::noteRealOverWholes(const Expr& whole, const IrType& left, const IrType& right) {
    const ExprBinary& binary = cast<ExprBinary>(whole);
    if (!isRealArithmeticOp(binary.op)) return;
    bool realLeft = isUntypedReal(binary.left);
    bool realRight = isUntypedReal(binary.right);
    if (!realLeft && !realRight) return;
    // `(7 / 2) * 1.0` stays what it says, a whole division: only a whole number that is not itself a sum of literals.
    if ((!realLeft && isLiteralArithmetic(binary.left)) || (!realRight && isLiteralArithmetic(binary.right))) return;
    if ((realLeft || IrTypes::isInteger(left)) && (realRight || IrTypes::isInteger(right))) realOverWholes.insert(nodeId(whole));
}

bool TypeResolver::isLiteralValue(const Expr& expr) { return isLiteralOperand(expr) || isRealOperand(expr); }

/** Whether [expr] calls a generic function whose arguments, all literals, are all that would bind its type parameters. */
bool TypeResolver::isLiteralBoundCall(const Expr& expr) {
    const ExprCall* call = as<ExprCall>(expr);
    if (!call || !call->typeArgs.empty() || call->args.empty() || call->receiver) return false;
    const FunctionSymbol* func = table.lookupFunction(call->callee);
    if (!func || func->typeParams.empty()) return false;
    for (const Expr& argument : call->args) {
        if (!isUntypedLiteral(argument)) return false;
    }
    return true;
}

/** Whether [expr] states no width of its own: a literal, a conditional of literals, or arithmetic on literals alone. */
bool TypeResolver::isUntypedLiteral(const Expr& expr) {
    return isUntypedIntLiteral(expr) || isLiteralArithmetic(expr) || isUntypedReal(expr);
}

std::vector<Expr> TypeResolver::literalLeaves(const Expr& expr) {
    if (untypedIntLiteral(expr)) return {expr};
    if (const ExprGrouping* grouping = as<ExprGrouping>(expr)) return literalLeaves(grouping->expr);
    if (const ExprUnary* unary = as<ExprUnary>(expr)) return literalLeaves(unary->operand);
    if (const ExprBinary* binary = as<ExprBinary>(expr)) return concat(literalLeaves(binary->left), literalLeaves(binary->right));
    return {};
}

void TypeResolver::seedLiteralWidth(const Expr& expr, const IrType& width) {
    // What lands in a `Long?` is computed as the `Long` it holds.
    if (const IrTypeNullable* optional = irAs<IrTypeNullable>(width)) return seedLiteralWidth(expr, optional->inner);
    bool integer = IrTypes::isInteger(width) && isLiteralArithmetic(expr);
    if (!integer && !(IrTypes::isFloat(width) && isRealLiteralArithmetic(expr))) return;
    if (const ExprGrouping* grouping = as<ExprGrouping>(expr)) {
        seedLiteralWidth(grouping->expr, width);
    } else if (const ExprUnary* unary = as<ExprUnary>(expr)) {
        seedLiteralWidth(unary->operand, width);
    } else {
        literalWidths[nodeId(expr)] = width;
    }
}

const VariableSymbol* TypeResolver::writeRoot(const Expr& target) {
    switch (target.kind()) {
        case ExprKind::Identifier: return table.lookupVariable(cast<ExprIdentifier>(target).name);
        // A borrow points at its operand, so a write through one lands there.
        case ExprKind::Isolated: {
            const ExprIsolated& isolated = cast<ExprIsolated>(target);
            return isBorrow(isolated.op) ? writeRoot(isolated.value) : nullptr;
        }
        case ExprKind::Member: return writeRoot(cast<ExprMember>(target).target);
        case ExprKind::SafeMember: return writeRoot(cast<ExprSafeMember>(target).target);
        case ExprKind::Index: return writeRoot(cast<ExprIndex>(target).target);
        case ExprKind::Grouping: return writeRoot(cast<ExprGrouping>(target).expr);
        default: return nullptr;
    }
}

void TypeResolver::resolveExchange(const StmtExchange& stmt) {
    std::function<std::optional<std::string>(const Expr&)> root = [&](const Expr& expr) -> std::optional<std::string> {
        if (const ExprIdentifier* id = as<ExprIdentifier>(expr)) return id->name;
        if (const ExprMember* member = as<ExprMember>(expr)) return root(member->target);
        if (const ExprIndex* index = as<ExprIndex>(expr)) return root(index->target);
        return std::nullopt;
    };
    // Calls can invalidate an earlier resolved address by resizing/rebinding
    // its owner. Admit them only once location loans span header evaluation.
    std::function<bool(const Expr&)> stable = [&](const Expr& expr) -> bool {
        switch (expr.kind()) {
            case ExprKind::Identifier: {
                const VariableSymbol* variable = table.lookupVariable(cast<ExprIdentifier>(expr).name);
                return !(variable && variable->hasStorageEffects);
            }
            case ExprKind::IntLiteral: return true;
            case ExprKind::Grouping: return stable(cast<ExprGrouping>(expr).expr);
            // A named-type operator is a call too, even without call syntax.
            // Same-type integer operators lower directly to built-in IR.
            case ExprKind::Binary: {
                const ExprBinary& binary = cast<ExprBinary>(expr);
                if (!stable(binary.left) || !stable(binary.right)) return false;
                IrType left = resolveExpr(binary.left);
                return IrTypes::isInteger(left) && irEquals(left, resolveExpr(binary.right));
            }
            case ExprKind::Unary: {
                const ExprUnary& unary = cast<ExprUnary>(expr);
                return stable(unary.operand) && IrTypes::isInteger(resolveExpr(unary.operand));
            }
            case ExprKind::IncDec: {
                const ExprIncDec& incDec = cast<ExprIncDec>(expr);
                return is<ExprIdentifier>(incDec.target) && stable(incDec.target);
            }
            case ExprKind::Index: {
                const ExprIndex& index = cast<ExprIndex>(expr);
                return stable(index.target) && stable(index.index) && irIs<IrTypeArray>(resolveExpr(index.target));
            }
            case ExprKind::Member: {
                const ExprMember& member = cast<ExprMember>(expr);
                if (!stable(member.target)) return false;
                const IrTypeNamed* named = irAs<IrTypeNamed>(resolveExpr(member.target));
                if (!named) return false;
                const StructType* structType = table.lookupStruct(named->name);
                return structType && structType->field(member.name);
            }
            default: return false;
        }
    };
    auto location = [&](const Expr& expr) -> IrType {
        if (!stable(expr)) {
            errors.push_back("line " + str(stmt.line) +
                             ": exchange requires stable variable, field, or array-element locations; calls, lazy/reactive storage, and raw "
                             "dereferences need location-loan support");
            return IrType{};
        }
        IrType type = resolveExpr(expr);
        if (!type) return IrType{};
        if (std::optional<std::string> owner = root(expr)) {
            checkBorrowConflict(*owner, true, stmt.line);
            const ActiveBorrow* active = borrowHeldBy(*owner);
            if (sharedBorrowedNames.contains(*owner) || (active && !active->exclusive)) {
                errors.push_back("line " + str(stmt.line) + ": cannot exchange through shared borrow '" + *owner + "'");
            }
        }
        if (const ExprIdentifier* id = as<ExprIdentifier>(expr)) {
            const VariableSymbol* variable = table.lookupVariable(id->name);
            if (!(variable && variable->mutable_)) errors.push_back("line " + str(stmt.line) + ": exchange requires mutable binding '" + id->name + "'");
            if (borrowedNames.contains(id->name) || borrowHeldBy(id->name)) {
                errors.push_back("line " + str(stmt.line) + ": exchanging a borrowed binding requires address-preserving borrow lowering");
            }
        } else if (const ExprMember* member = as<ExprMember>(expr)) {
            checkValueMutable(member->target, stmt.line, "exchange a field");
            IrType base = resolveExpr(member->target);
            const IrTypeNamed* named = irAs<IrTypeNamed>(base);
            const StructType* structType = named ? table.lookupStruct(named->name) : nullptr;
            const StructField* field = structType ? structType->field(member->name) : nullptr;
            const StructType* baseStruct = table.lookupStruct(named ? named->name : "");
            if (!field || !field->mutable_ || (baseStruct && baseStruct->isUnion)) {
                errors.push_back("line " + str(stmt.line) + ": exchange requires a mutable stored pack field '" + member->name + "'");
            }
        } else if (const ExprIndex* index = as<ExprIndex>(expr)) {
            checkValueMutable(index->target, stmt.line, "exchange an array element");
            if (!irIs<IrTypeArray>(resolveExpr(index->target))) {
                errors.push_back("line " + str(stmt.line) +
                                 ": exchange indexing requires built-in array storage; accessor calls and raw pointers are not exchange locations");
            }
        } else {
            errors.push_back("line " + str(stmt.line) + ": invalid exchange location");
        }
        return type;
    };
    IrType left = location(stmt.left);
    IrType right = location(stmt.right);
    if (left && right && !irEquals(left, right)) {
        errors.push_back("line " + str(stmt.line) + ": exchange locations must have the same type, got " + toString(left) + " and " + toString(right));
    }
    // An owner and one of its projections cannot both participate.
    std::function<std::optional<std::vector<std::string>>(const Expr&)> path = [&](const Expr& expr) -> std::optional<std::vector<std::string>> {
        if (const ExprIdentifier* id = as<ExprIdentifier>(expr)) return std::vector<std::string>{id->name};
        if (const ExprMember* member = as<ExprMember>(expr)) {
            std::optional<std::vector<std::string>> base = path(member->target);
            if (base) base->push_back("." + member->name);
            return base;
        }
        if (const ExprIndex* index = as<ExprIndex>(expr)) {
            std::optional<std::vector<std::string>> base = path(index->target);
            if (base) base->push_back("[]");
            return base;
        }
        return std::nullopt;
    };
    std::optional<std::vector<std::string>> a = path(stmt.left);
    std::optional<std::vector<std::string>> c = path(stmt.right);
    if (a && c && a->size() != c->size()) {
        size_t common = std::min(a->size(), c->size());
        if (std::equal(a->begin(), a->begin() + (std::ptrdiff_t)common, c->begin())) {
            errors.push_back("line " + str(stmt.line) + ": exchange locations partially overlap an owner and its projection");
        }
    }
    if (left) placeChanged(ChangeKind::REPLACED, stmt.left, left, "exchanges '" + borrowSpelling(stmt.left) + "'", stmt.line);
    if (right) placeChanged(ChangeKind::REPLACED, stmt.right, right, "exchanges '" + borrowSpelling(stmt.right) + "'", stmt.line);
}

std::string TypeResolver::loopVariableWrite(const std::string& name, int32_t line) {
    return "line " + str(line) + ": '" + name +
           "' is the loop's variable, bound afresh on every iteration - writing it would not change what the loop visits; step a 'while' loop by "
           "hand, or copy it into a 'var'";
}

bool TypeResolver::checkValueMutable(const Expr& target, int32_t line, const std::string& what) {
    if (const ExprIdentifier* rootId = pathRoot(target)) checkCapture(rootId->name, line);
    if (IrType pointer = readonlyPointerOnWritePath(target)) {
        errors.push_back("line " + str(line) + ": cannot write through '" + toString(pointer) + "' - use a mutable '^' pointer");
        return false;
    }
    // A write that lands behind a pointer changes the memory pointed at, not
    // the value holding the pointer; the pointer's own type decides it.
    if (writesThroughPointer(target)) return true;
    if (lendingRoot(target)) return !refusesLentWrite(target, line, what);
    const VariableSymbol* root = writeRoot(target);
    if (!root) return true;
    if (std::optional<std::string> reason = sharedBorrowOf(*root)) {
        errors.push_back("line " + str(line) + ": cannot " + what + " through '" + root->name + "' - " + *reason);
        return false;
    }
    // Creating a mutable borrow already has its own conflict message. A write
    // of the owner, while a shared borrow of it is live, is refused here.
    if (!startsWith(what, "borrow") && !startsWith(what, "call") && frozenBySharedBorrow(*root, line, what)) return false;
    // A narrowed read of a pack or an array is the pointer the optional holds,
    // so a write through it reaches the optional's value; any other narrowed
    // read is a copy, and a write to it would be lost.
    const VariableSymbol* const* proven = narrowed.get(root->name);
    if (proven && *proven == root) {
        IrType inner = irCast<IrTypeNullable>(root->type).inner;
        const IrTypeNamed* named = irAs<IrTypeNamed>(inner);
        const StructType* structType = named ? table.lookupStruct(named->name) : nullptr;
        bool heldByPointer = (structType && !structType->isBridge) || irIs<IrTypeArray>(inner);
        if (!heldByPointer) {
            errors.push_back("line " + str(line) + ": cannot " + what + " through '" + root->name + "' - it reads as '" + shown(inner) +
                             "' here because a test proved it non-null, and that reading is a copy; write through it where it is still '" +
                             shown(root->type) + "'");
            return false;
        }
    }
    if (root->valueMutable) {
        // What is written behind a pointer is no part of the value that holds it.
        if (startsWith(what, "borrow") || !irIs<IrTypePointer>(pathType(target))) noteChanged(root, line);
        return true;
    }
    errors.push_back("line " + str(line) + ": cannot " + what + " through '" + root->name +
                     "' - its value is immutable; declare it 'var' (or 'let' to fix only the name)");
    return false;
}

bool TypeResolver::refusesLentWrite(const Expr& target, int32_t line, const std::string& what) {
    // `view().n = 5`, `bump(view())`: a call that returns a borrow lends what
    // someone else owns - to change only when the borrow is a mutable one.
    Expr lender = lendingRoot(target);
    if (!lender) return false;
    const TypeRefReference* lent = lentBorrow(lender);
    if (lent->kind == RefKind::MUTABLE) return false;
    errors.push_back("line " + str(line) + ": cannot " + what + " through '" + lentSpelling(lender) + "' - it lends a shared borrow ('" +
                     lentTypeSpelling(lender) + "'), which may not be changed");
    return true;
}

bool TypeResolver::frozenBySharedBorrow(const VariableSymbol& root, int32_t line, const std::string& what) {
    // The borrow binding itself is not the owner. A write through an exclusive
    // borrow is the borrow's own right; a write of the owner is not.
    if (root.sharedBorrow || activeBorrows.get(&root)) return false;
    for (const ActiveBorrow& borrow : liveBorrowsOf(root.name)) {
        if (borrow.exclusive) continue;
        errors.push_back("line " + str(line) + ": cannot " + what + " through '" + root.name + "' while a shared borrow of it is active from line " +
                         str(borrow.line) + "; the owner may not be written while that borrow is live");
        return true;
    }
    return false;
}

std::optional<std::string> TypeResolver::sharedBorrowOf(const VariableSymbol& root) {
    std::string fix = root.receiver ? "declare the member with a '!.' receiver to change it" : "borrow it exclusively ('!') to change it";
    std::string what = root.receiver ? "a shared receiver ('" + root.name + "&')" : std::string("a shared borrow");
    if (root.sharedBorrow) return "'" + root.name + "' is " + what + ", which may not be changed; " + fix;
    const ActiveBorrow* active = activeBorrows.get(&root);
    if (active && !active->exclusive) return "'" + root.name + "' is a shared borrow of '" + active->owner + "', which may not be changed";
    return std::nullopt;
}

IrType TypeResolver::readonlyPointerOnWritePath(const Expr& target) {
    Expr owner;
    switch (target.kind()) {
        case ExprKind::Deref: owner = cast<ExprDeref>(target).target; break;
        case ExprKind::Member: owner = cast<ExprMember>(target).target; break;
        case ExprKind::Index: owner = cast<ExprIndex>(target).target; break;
        case ExprKind::Grouping: return readonlyPointerOnWritePath(cast<ExprGrouping>(target).expr);
        default: return IrType{};
    }
    IrType type = pathType(owner);
    const IrTypePointer* pointer = irAs<IrTypePointer>(type);
    if (pointer && !pointer->mutable_) return type;
    return readonlyPointerOnWritePath(owner);
}

bool TypeResolver::writesThroughPointer(const Expr& target) {
    switch (target.kind()) {
        case ExprKind::Index: {
            const Expr& owner = cast<ExprIndex>(target).target;
            return irIs<IrTypePointer>(pathType(owner)) || writesThroughPointer(owner);
        }
        case ExprKind::Member: {
            const Expr& owner = cast<ExprMember>(target).target;
            return irIs<IrTypePointer>(pathType(owner)) || writesThroughPointer(owner);
        }
        case ExprKind::Grouping: return writesThroughPointer(cast<ExprGrouping>(target).expr);
        default: return false;
    }
}

IrType TypeResolver::pathType(const Expr& expr) {
    switch (expr.kind()) {
        case ExprKind::Identifier: {
            const VariableSymbol* variable = table.lookupVariable(cast<ExprIdentifier>(expr).name);
            return variable ? variable->type : IrType{};
        }
        case ExprKind::Member: {
            const ExprMember& member = cast<ExprMember>(expr);
            const IrTypeNamed* named = irAs<IrTypeNamed>(pathType(member.target));
            const StructType* structType = named ? table.lookupStruct(named->name) : nullptr;
            const StructField* field = structType ? structType->field(member.name) : nullptr;
            return field ? field->type : IrType{};
        }
        case ExprKind::Index: {
            IrType owner = pathType(cast<ExprIndex>(expr).target);
            if (const IrTypeArray* array = irAs<IrTypeArray>(owner)) return array->element;
            if (const IrTypePointer* pointer = irAs<IrTypePointer>(owner)) return pointer->inner;
            return IrType{};
        }
        case ExprKind::Grouping: return pathType(cast<ExprGrouping>(expr).expr);
        case ExprKind::Deref: {
            const IrTypePointer* pointer = irAs<IrTypePointer>(pathType(cast<ExprDeref>(expr).target));
            return pointer ? pointer->inner : IrType{};
        }
        default: return IrType{};
    }
}

void TypeResolver::requireUnsafeForUnion(const std::string& name, int32_t line) {
    if (unsafeContext) return;
    errors.push_back("line " + str(line) + ": union '" + name +
                     "' can only be used inside an 'unsafe { … }' block - reading a member the program did not last write reinterprets its bytes");
}

IrType TypeResolver::resolveUnionCtor(const ExprCall& expr, const StructType& unionType) {
    IrType result = make(arena, IrTypeNamed{expr.callee});
    auto firstField = [&]() -> const StructField& {
        if (unionType.fields.empty()) failWith(FailureKind::NoSuchElement, "List is empty.");
        return unionType.fields.front();
    };
    if (expr.args.size() != 1) {
        errors.push_back("line " + str(expr.line) + ": union '" + expr.callee + "' is built from exactly one member, e.g. '" + expr.callee + "(" +
                         firstField().name + ": …)' - got " + str((long long)expr.args.size()) + " arguments");
        return result;
    }
    const Expr& argument = expr.args[0];
    const StructField* member = nullptr;
    const ExprNamedArg* named = as<ExprNamedArg>(argument);
    if (named) {
        for (const StructField& field : unionType.fields) {
            if (field.name == named->name) {
                member = &field;
                break;
            }
        }
        if (!member) {
            errors.push_back("line " + str(expr.line) + ": union '" + expr.callee + "' has no member '" + named->name + "'");
            return result;
        }
    } else {
        // A single positional argument initializes the first member, matching
        // how C initializes a union from a bare initializer.
        member = &firstField();
    }
    const Expr& value = named ? named->value : argument;
    IrType valueType = resolveExpr(value);
    if (!valueType) return result;
    if (!isCompatible(member->type, adoptLiteralType(value, valueType, member->type))) {
        errors.push_back("line " + str(expr.line) + ": member '" + member->name + "' of union '" + expr.callee + "': expected " + shown(member->type) +
                         ", got " + shown(valueType));
    }
    return result;
}

}  // namespace azora
