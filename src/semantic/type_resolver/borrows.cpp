// TypeResolver: : live borrows and
// their conflicts, moves (branch and loop rules, `take`/`lend` against borrowed
// parameters, field moves), capture modes, owned-place spellings.
#include "semantic/type_resolver.h"

#include "base/collections.h"
#include "base/text.h"
#include "frontend/ast_util.h"
#include "ir/mangling.h"

#include <algorithm>
#include <cctype>

namespace azora {

const TypeResolver::ActiveBorrow* TypeResolver::borrowHeldBy(const std::string& name) {
    const VariableSymbol* holder = table.lookupVariable(name);
    return holder ? activeBorrows.get(holder) : nullptr;
}

std::vector<TypeResolver::ActiveBorrow> TypeResolver::liveBorrowsOf(const std::string& owner) {
    std::vector<ActiveBorrow> out;
    for (const auto& [holder, borrow] : activeBorrows) {
        if (borrow.owner == owner && table.isInScope(*holder)) out.push_back(borrow);
    }
    for (const ActiveBorrow& borrow : pendingBorrows) {
        if (borrow.owner == owner) out.push_back(borrow);
    }
    return out;
}

void TypeResolver::checkBorrowConflict(const std::string& owner, bool exclusive, int32_t line) {
    std::vector<ActiveBorrow> live = liveBorrowsOf(owner);
    auto conflict = std::find_if(live.begin(), live.end(), [&](const ActiveBorrow& b) { return exclusive || b.exclusive; });
    if (conflict == live.end()) return;
    std::string existing = conflict->exclusive ? "a mutable borrow" : "a shared borrow";
    std::string attempted = exclusive ? "mutably" : "immutably";
    errors.push_back("line " + str(line) + ": cannot borrow '" + owner + "' " + attempted + " - " + existing + " of it is still active from line " +
                     str(conflict->line) + "; a mutable borrow must be exclusive for its lifetime");
}

void TypeResolver::checkNotMutablyBorrowed(const std::string& name, int32_t line) {
    std::vector<ActiveBorrow> live = liveBorrowsOf(name);
    auto exclusive = std::find_if(live.begin(), live.end(), [](const ActiveBorrow& b) { return b.exclusive; });
    if (exclusive == live.end()) return;
    errors.push_back("line " + str(line) + ": cannot use '" + name + "' while a mutable borrow of it is active from line " + str(exclusive->line) +
                     "; the borrow is exclusive for its lifetime");
}

std::optional<TypeResolver::CallBorrow> TypeResolver::callBorrow(const Expr& arg, int32_t index, const FunctionSymbol& func, bool receiver /*= false*/) {
    if (!arg) return std::nullopt;
    std::optional<std::string> parameter;
    if (!receiver) parameter = index >= 0 && (size_t)index < func.paramNames.size() ? func.paramNames[(size_t)index] : str(index + 1);
    bool exclusiveParameter = func.exclusiveParams.contains(index);
    if (const ExprIsolated* isolated = as<ExprIsolated>(arg)) {
        if (isolated->op == OwnershipOp::TAKE || isolated->op == OwnershipOp::LEND) {
            return CallBorrow{arg, parameter, false, isolated->op, held.changes.size()};
        }
        if (!isBorrow(isolated->op)) return std::nullopt;
        bool exclusive = isolated->op == OwnershipOp::BORROW || exclusiveParameter || lendsMutably(isolated->value);
        return CallBorrow{arg, parameter, exclusive, std::nullopt, held.changes.size()};
    }
    if (exclusiveParameter) return CallBorrow{arg, parameter, true, std::nullopt, held.changes.size()};
    if (func.sharedParams.contains(index)) return CallBorrow{arg, parameter, lendsMutably(arg), std::nullopt, held.changes.size()};
    return std::nullopt;
}

bool TypeResolver::lendsMutably(const Expr& value) {
    // What a `T!` a call lends is reached through stays borrowed mutably for
    // as long as anything reached through it is in use.
    Expr lender = lendingRoot(value);
    const TypeRefReference* lent = lender ? lentBorrow(lender) : nullptr;
    return lent && lent->kind == RefKind::MUTABLE;
}

void TypeResolver::rememberLenders(const void* call, const FunctionSymbol& func, const std::vector<std::pair<int32_t, Expr>>& passed) {
    const TypeRefReference* lent = lentOrNone(func.returnTypeRef);
    if (!lent) {
        if (!holdsPlace(func.returnType)) return;
        std::vector<std::pair<Expr, bool>> given;
        for (const auto& [index, argument] : passed) {
            if (argument) given.emplace_back(argument, func.sharedParams.contains(index) || func.exclusiveParams.contains(index));
        }
        givenTo[call] = std::move(given);
        return;
    }
    // `T&|a|`, `T&|...rest|` and `T&|self.0|` name the parameter the borrow
    // comes from; with no fence it may come from any borrowed one.
    std::vector<std::string> named;
    for (const std::string& origin : lent->origins) named.push_back(substringBefore(removePrefix(origin, "..."), "."));
    std::vector<Expr> from;
    int32_t source = -1;
    for (const auto& [index, argument] : passed) {
        if (!argument || !(func.sharedParams.contains(index) || func.exclusiveParams.contains(index))) continue;
        std::string name = index >= 0 && (size_t)index < func.paramNames.size() ? func.paramNames[(size_t)index] : std::string();
        if (!named.empty() && !contains(named, name)) continue;
        from.push_back(argument);
        source = index;
    }
    lenders[call] = std::move(from);
    lentFields.erase(call);
    if (!func.directReturn || lenders[call].size() != 1 || source < 0 || (size_t)source >= func.params.size()) return;

    // A stored field is a place, including a reference field (constructors
    // check exclusive fields against the other arguments). A computed
    // property has no such guarantee, so keep its whole origin.
    Expr value = func.directReturn;
    std::vector<std::string> steps;
    while (const ExprMember* member = as<ExprMember>(value)) {
        steps.push_back("." + member->name);
        value = member->target;
    }
    const ExprIdentifier* root = as<ExprIdentifier>(value);
    const auto& [parameter, type] = func.params[(size_t)source];
    if (!root || root->name != parameter || steps.empty()) return;
    std::reverse(steps.begin(), steps.end());
    IrType current = type;
    for (const std::string& step : steps) {
        const IrTypeNamed* owner = irAs<IrTypeNamed>(current);
        const StructType* pack = owner ? table.lookupStruct(owner->name) : nullptr;
        if (!pack) return;
        auto field = std::find_if(pack->fields.begin(), pack->fields.end(), [&](const StructField& f) { return step == "." + f.name; });
        if (field == pack->fields.end()) return;
        current = field->type;
    }
    lentFields[call] = std::move(steps);
}

std::vector<std::vector<std::string>> TypeResolver::borrowedPlaces(const Expr& value) {
    // What a call lends lies somewhere in what it borrows from, so whatever is
    // reached through it may be anything those arguments reach.
    if (Expr lender = lendingRoot(value)) {
        if (const ExprCast* cast_ = as<ExprCast>(lender)) return borrowedPlaces(cast_->expr);
        std::vector<std::vector<std::string>> out;
        auto found = lenders.find(nodeId(lender));
        if (found == lenders.end()) return out;
        auto fields = lentFields.find(nodeId(lender));
        for (const Expr& origin : found->second) {
            for (std::vector<std::string>& place : borrowedPlaces(origin)) {
                if (fields != lentFields.end() && !lendingRoot(origin)) place.insert(place.end(), fields->second.begin(), fields->second.end());
                out.push_back(std::move(place));
            }
        }
        return out;
    }
    switch (value.kind()) {
        case ExprKind::Identifier: {
            const std::string& name = cast<ExprIdentifier>(value).name;
            if (!table.lookupVariable(name)) return {};
            return {std::vector<std::string>{name}};
        }
        // A computed member makes a new value on each read, so it borrows
        // nothing of its target.
        case ExprKind::Member: {
            const ExprMember& member = cast<ExprMember>(value);
            if (isComputedMember(member)) return {};
            std::vector<std::vector<std::string>> places = borrowedPlaces(member.target);
            for (std::vector<std::string>& place : places) place.push_back("." + member.name);
            return places;
        }
        // An element is told apart from another only by two different literal
        // indices; any other index may name the same one.
        case ExprKind::Index: {
            const ExprIndex& index = cast<ExprIndex>(value);
            std::vector<std::vector<std::string>> places = borrowedPlaces(index.target);
            const ExprIntLiteral* literal = as<ExprIntLiteral>(index.index);
            for (std::vector<std::string>& place : places) place.push_back(literal ? "[" + str(literal->value) + "]" : "[]");
            return places;
        }
        case ExprKind::Grouping: return borrowedPlaces(cast<ExprGrouping>(value).expr);
        case ExprKind::Isolated: return borrowedPlaces(cast<ExprIsolated>(value).value);
        default: return {};
    }
}

bool TypeResolver::samePlaceMayBeReached(const std::vector<std::string>& a, const std::vector<std::string>& b) {
    // One place holds the other when its path is where the other's begins:
    // `box` holds `box.value`, and `pair.left` is apart from `pair.right`.
    for (size_t i = 0; i < a.size() && i < b.size(); i++) {
        if (a[i] == b[i]) continue;
        bool elements = startsWith(a[i], "[") && startsWith(b[i], "[");
        if (elements && (a[i] == "[]" || b[i] == "[]")) continue;
        return false;
    }
    return true;
}

bool TypeResolver::refusedAsAPendingBorrow(const Expr& earlier, const Expr& later) {
    // `f(box.!, box)` reads 'box' while its written borrow is live,
    // `f(box.&, box.!)` borrows it twice in one statement, `f(box.&, take box)`
    // moves it while it is borrowed, and `f(take box, box)` reads it after the
    // move: each already has an error of its own.
    const ExprIsolated* written = as<ExprIsolated>(earlier);
    if (!written) return false;
    const ExprIsolated* again = as<ExprIsolated>(later);
    // `take pair.left` leaves only that field unreadable, so only a later
    // read through it is refused already.
    if (written->op == OwnershipOp::TAKE && is<ExprMember>(written->value)) {
        std::optional<std::string> taken = movablePath(written->value);
        std::optional<std::string> read = movablePath(again ? again->value : later);
        return taken && read && (*read == *taken || startsWith(*read, *taken + "."));
    }
    if (!movableRootName(written->value)) return false;
    if (written->op == OwnershipOp::BORROW || written->op == OwnershipOp::TAKE) return true;
    if (written->op != OwnershipOp::SHARE) return false;
    return again && again->op != OwnershipOp::SHARE && movableRootName(again->value);
}

void TypeResolver::checkCallBorrowsApart(const std::vector<CallBorrow>& borrows, const std::string& callee, int32_t line,
                                         const std::vector<ActiveBorrow>& before) {
    // Every argument a call borrows is borrowed for the whole call, so a
    // mutable one must reach nothing another argument reaches - the callee
    // could change what the other one reads, or both could write it - and one
    // the callee is given must reach nothing another one borrows or is given.
    size_t told = errors.size();
    std::vector<std::vector<std::vector<std::string>>> places;
    for (const CallBorrow& borrow : borrows) places.push_back(borrowedPlaces(borrow.value));
    auto spelling = [&](const CallBorrow& borrow) {
        const ExprIsolated* written = as<ExprIsolated>(borrow.value);
        return borrowSpelling(written ? written->value : borrow.value);
    };
    auto role = [](const CallBorrow& borrow) { return borrow.parameter ? "'" + *borrow.parameter + "'" : std::string("the receiver"); };
    auto passed = [&](const CallBorrow& borrow) {
        std::string spelled = "'" + (borrow.gives ? std::string(azora::spelling(*borrow.gives)) + " " : std::string()) + spelling(borrow) + "'";
        return borrow.parameter ? spelled + " to '" + *borrow.parameter + "'" : spelled + " as the receiver";
    };
    auto reached = [&](size_t i, size_t j) {
        for (const std::vector<std::string>& a : places[i]) {
            for (const std::vector<std::string>& b : places[j]) {
                if (samePlaceMayBeReached(a, b)) return true;
            }
        }
        return false;
    };
    for (size_t i = 0; i < borrows.size(); i++) {
        for (size_t j = i + 1; j < borrows.size(); j++) {
            const CallBorrow& first = borrows[i];
            const CallBorrow& second = borrows[j];
            if (!first.exclusive && !second.exclusive && !first.gives && !second.gives) continue;
            if (!reached(i, j)) continue;
            if (refusedAsAPendingBorrow(first.value, second.value)) continue;
            std::string why;
            if (first.gives && second.gives) {
                why = role(first) + " and " + role(second) + " would both take ownership of '" + spelling(first) + "' for the call, and a value has one owner at a time";
            } else if (first.gives || second.gives) {
                const CallBorrow& given = first.gives ? first : second;
                const CallBorrow& borrowing = first.gives ? second : first;
                std::string verb = *given.gives == OwnershipOp::TAKE ? " takes '" : " is lent '";
                why = role(given) + verb + spelling(given) + "' while " + role(borrowing) + " borrows '" + spelling(borrowing) +
                      "', and a value may not change owners while it is borrowed";
            } else {
                const CallBorrow& mutable_ = first.exclusive ? first : second;
                why = role(mutable_) + " borrows '" + spelling(mutable_) + "' mutably, and a mutable borrow must be exclusive for its lifetime";
            }
            int32_t location = line;
            Expr a = lendingRoot(first.value);
            Expr b = lendingRoot(second.value);
            if (a && b && a.line() > 0 && b.line() > 0) {
                // Point at the conflicting call even if both calls have the same spelling.
                auto site = [](const Expr& loan) {
                    std::string where = str(loan.line());
                    if (loan.column() > 0) where += ":" + str(loan.column());
                    return where;
                };
                location = b.line();
                why += " (loans at " + site(a) + " and " + site(b) + ")";
            }
            errors.push_back("line " + str(location) + ": cannot pass " + passed(first) + " and " + passed(second) + " of '" + callee + "' in one call - " +
                             why + "; pass one of them a value of its own");
        }
    }
    checkImplicitBorrowsFree(borrows, places, callee, line, before);
    if (errors.size() == told) checkArgumentsStillThere(borrows, line);
}

void TypeResolver::checkImplicitBorrowsFree(const std::vector<CallBorrow>& borrows, const std::vector<std::vector<std::vector<std::string>>>& places,
                                            const std::string& callee, int32_t line, const std::vector<ActiveBorrow>& before) {
    // `change(box)` borrows 'box' mutably as `change(box.!)` does, so a shared
    // borrow of it still live - held by a binding, or written earlier in the
    // statement and not yet over - refuses it alike. A mutable one already
    // refuses any use of 'box'; what a call lends is checked at that call.
    for (size_t i = 0; i < borrows.size(); i++) {
        const CallBorrow& borrow = borrows[i];
        if (!borrow.exclusive || borrow.gives || lendingRoot(borrow.value)) continue;
        const ExprIsolated* written = as<ExprIsolated>(borrow.value);
        if (written && written->op == OwnershipOp::BORROW) continue;
        // Not lent, so the argument has one place.
        if (places[i].empty()) continue;
        const std::string& root = places[i].front().front();
        std::optional<std::string> holder;
        const ActiveBorrow* shared = nullptr;
        for (const auto& [binding, active] : activeBorrows) {
            if (active.owner == root && !active.exclusive && table.isInScope(*binding)) {
                holder = binding->name;
                shared = &active;
                break;
            }
        }
        if (!shared) {
            auto pending = std::find_if(before.begin(), before.end(), [&](const ActiveBorrow& b) { return b.owner == root && !b.exclusive; });
            if (pending != before.end()) shared = &*pending;
        }
        if (!shared) continue;
        std::string spelled = borrowSpelling(written ? written->value : borrow.value);
        std::string passed = borrow.parameter ? "'" + spelled + "' to '" + *borrow.parameter + "'" : "'" + spelled + "' as the receiver";
        std::string role = borrow.parameter ? "'" + *borrow.parameter + "'" : std::string("the receiver");
        std::string existing = holder ? "the shared borrow '" + *holder + "' of '" + root + "'" : "a shared borrow of '" + root + "'";
        errors.push_back("line " + str(line) + ": cannot pass " + passed + " of '" + callee + "' - " + role + " borrows '" + spelled + "' mutably, but " +
                         existing + " is still active from line " + str(shared->line) + "; a mutable borrow must be exclusive for its lifetime");
    }
}

void TypeResolver::checkNotWalked(const Expr& changed, const std::string& verb, int32_t line) {
    if (walkedArrays.empty()) return;
    for (const std::vector<std::string>& place : borrowedPlaces(changed)) checkNotWalked(place, verb, line);
}

void TypeResolver::checkNotWalked(const std::vector<std::string>& place, const std::string& verb, int32_t line) {
    for (WalkedArray& walked : walkedArrays) {
        // Replacing what holds the array replaces the array.
        bool reaches = place.size() <= walked.place.size() && std::equal(place.begin(), place.end(), walked.place.begin());
        if (!reaches || (verb != "replace" && place.size() != walked.place.size())) continue;
        if (table.lookupVariable(place[0]) != walked.root) continue;
        // `items.removeAt(i)` before a `break` is the last thing the loop sees of it; a lambda kept for later runs after the loop.
        if (leavingBlocks > walked.leaving) {
            if (verb != "add to" && verb != "insert into") walked.mended = true;
            continue;
        }
        if (std::any_of(openLambdas.begin() + (std::ptrdiff_t)walked.lambdas, openLambdas.end(), [](const OpenLambda& l) { return !l.isInlineBlock; })) {
            continue;
        }
        errors.push_back("line " + str(line) + ": cannot " + verb + " '" + join(place, "") + "' inside the 'for' that walks it (line " +
                         str(walked.line) + "): the loop goes over the elements it began with; walk it by position, or make the change after the loop");
        return;
    }
}

void TypeResolver::checkLeavesLoop(const std::string& word, const std::optional<std::string>& label, int32_t line) {
    if (openLambdas.empty()) return;
    const OpenLambda& lambda = openLambdas.back();
    bool inside = label ? std::find(lambda.labels.begin(), lambda.labels.end(), *label) != lambda.labels.end() : lambda.loops > 0;
    if (inside) return;
    if (lambda.isInlineBlock) {
        table.defineBlockLeave(lambda.site, word, line);
        return;
    }
    errors.push_back("line " + str(line) + ": '" + word + "' has no loop to act on inside this lambda, which may run after the loop around it has ended; " +
                     "write 'return' to leave the lambda");
}

bool TypeResolver::borrowsParameter(const FunctionSymbol& func, int32_t index) {
    if (func.exclusiveParams.contains(index) || func.sharedParams.contains(index)) return true;
    return index >= 0 && (size_t)index < func.paramTypeRefs.size() && lentOrNone(func.paramTypeRefs[(size_t)index]);
}

void TypeResolver::checkNotGivenToBorrow(const Expr& arg, int32_t index, const FunctionSymbol& func, const std::string& callee, int32_t line) {
    const ExprIsolated* isolated = as<ExprIsolated>(arg);
    if (!isolated || (isolated->op != OwnershipOp::TAKE && isolated->op != OwnershipOp::LEND)) return;
    // What a `when` gives is a value made for the call, as what an `if` gives is.
    if (!whenValueRead(arg).empty()) return;
    std::string name = index >= 0 && (size_t)index < func.paramNames.size() ? func.paramNames[(size_t)index] : str(index + 1);
    const TypeRefReference* shown = index >= 0 && (size_t)index < func.paramTypeRefs.size() ? lentOrNone(func.paramTypeRefs[(size_t)index]) : nullptr;
    std::string sigil = func.exclusiveParams.contains(index) || (shown && shown->kind == RefKind::MUTABLE) ? "!" : "&";
    const ExprIdentifier* operand = as<ExprIdentifier>(isolated->value);
    std::string fix = operand ? "'" + operand->name + "." + sigil + "'" : "it with '." + sigil + "'";
    errors.push_back("line " + str(line) + ": cannot " + spelling(isolated->op) + " " + (operand ? "'" + operand->name + "'" : std::string("a value")) +
                     " to parameter '" + name + "' of '" + callee +
                     "' - the parameter borrows, so it never takes ownership and the value would be given away for nothing; write " + fix +
                     " to borrow it for the call");
}

bool TypeResolver::isLend(const Expr& arg) {
    const ExprIsolated* isolated = as<ExprIsolated>(arg);
    return isolated && isolated->op == OwnershipOp::LEND;
}

void TypeResolver::checkLend(const Expr& arg, int32_t index, const FunctionSymbol& func, const std::string& callee, int32_t line) {
    std::string name = index >= 0 && (size_t)index < func.paramNames.size() ? func.paramNames[(size_t)index] : str(index + 1);
    bool returns = func.returnedParams.contains(index);
    if (isLend(arg) && !returns) {
        errors.push_back("line " + str(line) + ": cannot lend to parameter '" + name + "' of '" + callee +
                         "' - it does not give ownership back; declare it '" + name + ": lend …' to lend to it, or write 'take' to give the value away");
    } else if (returns && !isLend(arg)) {
        errors.push_back("line " + str(line) + ": parameter '" + name + "' of '" + callee +
                         "' gives ownership back, so its argument is lent; write 'lend' before it");
    }
}

std::optional<std::string> TypeResolver::movablePath(const Expr& target) {
    switch (target.kind()) {
        case ExprKind::Identifier: {
            const std::string& name = cast<ExprIdentifier>(target).name;
            return table.lookupVariable(name) ? std::optional<std::string>(name) : std::nullopt;
        }
        case ExprKind::Member: {
            const ExprMember& member = cast<ExprMember>(target);
            std::optional<std::string> base = movablePath(member.target);
            if (!base) return std::nullopt;
            return *base + "." + member.name;
        }
        case ExprKind::Grouping: return movablePath(cast<ExprGrouping>(target).expr);
        default: return std::nullopt;
    }
}

const ExprIdentifier* TypeResolver::pathRoot(const Expr& target) {
    switch (target.kind()) {
        case ExprKind::Identifier: return &cast<ExprIdentifier>(target);
        case ExprKind::Member: return pathRoot(cast<ExprMember>(target).target);
        case ExprKind::Grouping: return pathRoot(cast<ExprGrouping>(target).expr);
        default: return nullptr;
    }
}

void TypeResolver::checkFieldMoveAccess(const Expr& target, OwnershipOp op, int32_t line) {
    if (!is<ExprMember>(target)) return;
    const ExprIdentifier* root = pathRoot(target);
    if (!root) return;
    const std::string& owner = root->name;
    std::optional<std::string> reason;
    if (sharedBorrowedNames.contains(owner)) {
        reason = "'" + owner + "' is a shared borrow, which may not be changed";
    } else if (borrowedNames.contains(owner)) {
        reason = std::nullopt;
    } else if (const ActiveBorrow* active = borrowHeldBy(owner); active && !active->exclusive) {
        reason = "'" + owner + "' is a shared borrow of '" + active->owner + "', which may not be changed";
    }
    if (!reason) return;
    std::optional<std::string> path = movablePath(target);
    errors.push_back("line " + str(line) + ": cannot " + spelling(op) + " '" + (path ? *path : std::string("null")) + "' - " + *reason +
                     "; take an exclusive borrow of '" + owner + "' to move a field out of it");
}

std::optional<std::string> TypeResolver::movableRootName(const Expr& target) {
    if (const ExprIdentifier* id = as<ExprIdentifier>(target)) {
        return table.lookupVariable(id->name) ? std::optional<std::string>(id->name) : std::nullopt;
    }
    // `take self.database` moves the field, not the owner; the owner stays
    // usable, so nothing is recorded against it (see the ownership model's
    // "moving out of fields" - the field's own state is left to a later pass).
    if (const ExprGrouping* grouping = as<ExprGrouping>(target)) return movableRootName(grouping->expr);
    return std::nullopt;
}

bool TypeResolver::isBoundInsideCurrentLambda(const std::string& name) {
    if (lambdaFrames.empty()) return false;
    const LambdaFrame& frame = lambdaFrames.back();
    if (frame.inferred.contains(name)) return true;
    std::optional<int32_t> index = table.variableScopeIndex(name);
    if (!index) return false;
    return *index >= frame.floor;
}

void TypeResolver::checkCaptureMode(const Capture& capture, const IrType& type) {
    switch (capture.mode) {
        case CaptureMode::SHARED:
        case CaptureMode::MUTABLE: break;
        case CaptureMode::MOVE: markMoved(capture.source, capture.source, capture.line); break;
        case CaptureMode::COPY: {
            // Only meaningful once the capability lattice is in scope - see
            // checkByValueTransfer for why.
            if (!table.conformsTo("Int", "Copy")) return;
            std::optional<std::string> name = conformanceName(type);
            if (!name) return;
            if (currentFuncTypeParams.contains(*name)) return;
            if (table.conformsTo(*name, "Copy")) return;
            std::vector<std::string> fixes;
            fixes.push_back("'[" + capture.source + ".&]'");
            if (table.conformsTo(*name, "Clone")) fixes.push_back("'[" + capture.source + ".clone()]'");
            fixes.push_back("'[take " + capture.source + "]'");
            errors.push_back("line " + str(capture.line) + ": '" + capture.source + "' cannot be captured by copy - '" + *name +
                             "' is not Copy; write one of " + join(fixes, ", "));
            break;
        }
        case CaptureMode::CLONE: {
            if (!table.conformsTo("Int", "Copy")) return;
            std::optional<std::string> name = cloneConformanceName(type);
            if (!name) return;
            if (currentFuncTypeParams.contains(*name)) return;
            if (table.conformsTo(*name, "Clone")) return;
            errors.push_back("line " + str(capture.line) + ": '" + capture.source + "' cannot be captured by clone - '" + *name + "' is not Clone; write '[" +
                             capture.source + ".&]' to reference it, or '[take " + capture.source + "]' to move it");
            break;
        }
    }
}

std::optional<std::string> TypeResolver::ownedPlaceSpelling(const Expr& value) {
    switch (value.kind()) {
        case ExprKind::InferredMember: {
            const ExprInferredMember& member = cast<ExprInferredMember>(value);
            if (!member.scopeRead) return std::nullopt;
            if (auto owner = table.lookupInferredMember(member)) return *owner + "::" + member.name;
            return ownedPlaceSpelling(Expr(member.scopeRead));
        }
        case ExprKind::Identifier: {
            const std::string& name = cast<ExprIdentifier>(value).name;
            return table.lookupVariable(name) ? std::optional<std::string>(name) : std::nullopt;
        }
        // A member the target's pack does not store is a computed property:
        // each read makes a new value, which is a temporary, not a place.
        case ExprKind::Member: {
            const ExprMember& member = cast<ExprMember>(value);
            if (isComputedMember(member)) return std::nullopt;
            std::optional<std::string> base = ownedPlaceSpelling(member.target);
            if (!base) return std::nullopt;
            return *base + "." + member.name;
        }
        case ExprKind::Index: {
            std::optional<std::string> base = ownedPlaceSpelling(cast<ExprIndex>(value).target);
            if (!base) return std::nullopt;
            return *base + "[…]";
        }
        case ExprKind::Grouping: return ownedPlaceSpelling(cast<ExprGrouping>(value).expr);
        // What a pointer leads to is the block's own. A pack with an `oper.*` answers a call.
        case ExprKind::Deref: {
            const Expr& pointer = cast<ExprDeref>(value).target;
            std::optional<std::string> base = irIs<IrTypePointer>(storedPlaceType(pointer)) ? ownedPlaceSpelling(pointer) : std::nullopt;
            if (!base) return std::nullopt;
            return *base + ".*";
        }
        // What a call lends is owned where it came from, as a place's value is.
        case ExprKind::Call:
        case ExprKind::MethodCall:
        case ExprKind::Inject:
        case ExprKind::Cast: return lentBorrow(value) ? std::optional<std::string>(lentSpelling(value)) : std::nullopt;
        default: return std::nullopt;
    }
}

/** Whether [value] is `inject T` of the program's one `T`, which the program keeps. */
bool TypeResolver::isInstance(const Expr& value) {
    const ExprInject* inject = as<ExprInject>(value);
    const Definition* definition = inject ? table.definitions.only(inject->typeName) : nullptr;
    return definition && definition->lifetime == ProviderLifetime::SOLO;
}

/**
 * `value as? T` shows what it asks about, as a call declared to answer a `T&?` does: a cast owns nothing. A number, a text or
 * an enum's case is a value of its own, and so is what a type's own `oper as?` answers.
 */
void TypeResolver::rememberCheckedCast(const Expr& expr, const IrType& source, const IrType& target) {
    const ExprCast& c = cast<ExprCast>(expr);
    const TypeRefNullable* optional = as<TypeRefNullable>(c.targetType);
    const IrTypeNullable* maybe = irAs<IrTypeNullable>(target);
    const IrType& wanted = maybe ? maybe->inner : target;
    const IrTypeNamed* from = irAs<IrTypeNamed>(source);
    const IrTypeNamed* to = irAs<IrTypeNamed>(wanted);
    if (table.castMethod(from ? from->name : toString(source), "oper as?", to ? to->name : toString(wanted))) return;
    if (!table.castLends(wanted)) return;
    TypeRef shown = make(arena, TypeRefReference{RefKind::BORROWED, optional ? optional->inner : c.targetType});
    lentResults[nodeId(expr)] = make(arena, TypeRefNullable{shown});
    lenders[nodeId(expr)] = {c.expr};
}

TypeRef TypeResolver::callResultRef(const Expr& value) {
    if (isInstance(value)) {
        return make(arena, TypeRefReference{RefKind::MUTABLE, make(arena, TypeRefNamed{cast<ExprInject>(value).typeName})});
    }
    if (const ExprCall* call = as<ExprCall>(value)) {
        const FunctionSymbol* func = table.lookupFunction(call->callee);
        return func ? func->returnTypeRef : TypeRef{};
    }
    // The member the call resolved to, when it has; until then, the one
    // the receiver's declared type names.
    if (const ExprMethodCall* call = as<ExprMethodCall>(value)) {
        auto found = lentResults.find(nodeId(value));
        return found != lentResults.end() ? found->second : memberReturnRef(call->target, call->name, call->args);
    }
    // `shape as? Circle` shows the value it asks about.
    if (is<ExprCast>(value)) {
        auto found = lentResults.find(nodeId(value));
        return found != lentResults.end() ? found->second : TypeRef{};
    }
    return TypeRef{};
}

bool TypeResolver::isTuplePart(const Expr& value) {
    if (const ExprGrouping* grouping = as<ExprGrouping>(value)) return isTuplePart(grouping->expr);
    // A pattern reads the parts of a loop's row as members: `row.0`.
    const ExprMember* member = as<ExprMember>(value);
    return is<ExprTupleAccess>(value) || (member && !member->name.empty() && std::isdigit(static_cast<unsigned char>(member->name[0])));
}

const TypeRefReference* TypeResolver::lentIfThere(const Expr& value) {
    if (const ExprGrouping* grouping = as<ExprGrouping>(value)) return lentIfThere(grouping->expr);
    if (const ExprTryPropagate* passedOn = as<ExprTryPropagate>(value)) return lentIfThere(passedOn->expr);
    if (is<ExprMember>(value) || is<ExprTupleAccess>(value) || is<ExprDeref>(value)) {
        auto property = lentResults.find(nodeId(value));
        return property != lentResults.end() ? lentOrNone(property->second) : nullptr;
    }
    return lentOrNone(callResultRef(value));
}

std::optional<std::string> TypeResolver::shownBy(const Expr& value, const IrType& type) {
    if (const ExprGrouping* grouping = as<ExprGrouping>(value)) return shownBy(grouping->expr, type);
    auto either = [&](const Expr& a, const Expr& b) {
        std::optional<std::string> first = shownBy(a, type);
        return first ? first : shownBy(b, type);
    };
    if (const ExprIfExpr* choice = as<ExprIfExpr>(value)) return either(choice->thenExpr, choice->elseExpr);
    if (const ExprNullCoalesce* coalesce = as<ExprNullCoalesce>(value)) return either(coalesce->left, coalesce->right);
    if (const ExprCatchExpr* caught = as<ExprCatchExpr>(value)) return either(caught->expr, caught->fallback);
    if (lentIfThere(value)) return lentSpelling(value);
    // What is copied where it is kept is the name's own; so is a type parameter's value, which generic code never destroys.
    const IrTypeNullable* optional = irAs<IrTypeNullable>(type);
    if (!optional || placeTypeParam(value)) return std::nullopt;
    std::optional<std::string> held = conformanceName(optional->inner);
    if (held ? table.conformsTo(*held, "Copy") || currentFuncTypeParams.contains(*held) : !irIs<IrTypeArray>(optional->inner)) return std::nullopt;
    return ownedPlaceSpelling(value);
}

std::optional<std::string> TypeResolver::showsOnly(const std::string& name) {
    const VariableSymbol* variable = table.lookupVariable(name);
    if (!variable) return std::nullopt;
    if (variable->shownPlace) return "'" + name + "' shows '" + *variable->shownPlace + "', which it does not own";
    if (lentOrNone(variable->declaredRef)) return "'" + name + "' is a borrow, which owns nothing";
    return std::nullopt;
}

std::optional<std::string> TypeResolver::onlyLentPlace(const Expr& value) {
    if (lentIfThere(value)) return lentSpelling(value);
    if (Expr lender = lendingRoot(value)) return lentBorrow(lender)->kind == RefKind::MUTABLE ? std::nullopt : std::optional<std::string>(lentSpelling(value));
    std::optional<std::string> place = ownedPlaceSpelling(value);
    if (!place) return std::nullopt;
    std::string root = substringBefore(substringBefore(*place, "."), "[");
    const VariableSymbol* variable = table.lookupVariable(root);
    if (!variable) return std::nullopt;
    const ActiveBorrow* active = borrowHeldBy(root);
    bool shared = sharedBorrowedNames.contains(root) || variable->sharedBorrow || variable->shownPlace || (active && !active->exclusive);
    return shared ? place : std::nullopt;
}

const TypeRefReference* TypeResolver::lentBorrow(const Expr& value) {
    switch (value.kind()) {
        case ExprKind::Grouping: return lentBorrow(cast<ExprGrouping>(value).expr);
        case ExprKind::Call:
        case ExprKind::MethodCall:
        case ExprKind::Inject: return as<TypeRefReference>(callResultRef(value));
        case ExprKind::Cast: {
            const ExprCast& c = cast<ExprCast>(value);
            return c.kind == CastKind::STATIC ? as<TypeRefReference>(c.targetType) : nullptr;
        }
        default: return nullptr;
    }
}

Expr TypeResolver::lendingRoot(const Expr& target) {
    switch (target.kind()) {
        case ExprKind::Member: return lendingRoot(cast<ExprMember>(target).target);
        case ExprKind::Index: return lendingRoot(cast<ExprIndex>(target).target);
        case ExprKind::Grouping: return lendingRoot(cast<ExprGrouping>(target).expr);
        case ExprKind::Call:
        case ExprKind::MethodCall:
        case ExprKind::Inject:
        case ExprKind::Cast: return lentBorrow(target) ? target : Expr{};
        default: return Expr{};
    }
}

namespace {

/** [type] as its declarations spell it: `Storage<WorldPartition>`, not the module-qualified name. */
std::string unqualified(const TypeRef& type) {
    std::string text = toString(type);
    std::string out;
    std::string word;
    auto flush = [&] {
        out += substringAfterLast(word, "__");
        word.clear();
    };
    for (char c : text) {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '_') {
            word += c;
        } else {
            flush();
            out += c;
        }
    }
    flush();
    return out;
}

/** `view()`, `slotOf<Int>()`, `find(…)`: the call as written, arguments elided. */
std::string callSpelling(const ExprCall& call) {
    std::string out = substringAfterLast(call.callee, "__");
    if (!call.typeArgs.empty()) {
        std::vector<std::string> args;
        for (const TypeRef& arg : call.typeArgs) args.push_back(unqualified(arg));
        out += "<" + join(args, ", ") + ">";
    }
    return out + (call.args.empty() ? "()" : "(…)");
}

}  // namespace

std::string TypeResolver::lentSpelling(const Expr& value) {
    // An `inline func` reaches here as what it expands to; the call written is what to name.
    if (const ExprCall* written = table.semanticFacts.foldedCall(value)) return callSpelling(*written);
    auto base = [&](const Expr& owner) {
        if (is<ExprCall>(owner) || is<ExprMethodCall>(owner) || lentBorrow(owner)) return lentSpelling(owner);
        std::optional<std::string> place = ownedPlaceSpelling(owner);
        return place ? *place : std::string("…");
    };
    switch (value.kind()) {
        case ExprKind::Grouping: return lentSpelling(cast<ExprGrouping>(value).expr);
        case ExprKind::TryPropagate: return lentSpelling(cast<ExprTryPropagate>(value).expr);
        case ExprKind::Member: return base(cast<ExprMember>(value).target) + "." + cast<ExprMember>(value).name;
        case ExprKind::TupleAccess: return base(cast<ExprTupleAccess>(value).target) + "." + str(cast<ExprTupleAccess>(value).index);
        case ExprKind::Deref: return base(cast<ExprDeref>(value).target) + ".*";
        case ExprKind::Call: return callSpelling(cast<ExprCall>(value));
        case ExprKind::Inject: return "inject " + sourceSymbol(cast<ExprInject>(value).typeName);
        case ExprKind::MethodCall: {
            const ExprMethodCall& call = cast<ExprMethodCall>(value);
            return base(call.target) + "." + call.name + (call.args.empty() ? "()" : "(…)");
        }
        case ExprKind::Cast: {
            const ExprCast& c = cast<ExprCast>(value);
            // Parenthesised, so a member read or `.clone()` after it reads right.
            return "(" + base(c.expr) + (c.kind == CastKind::DYNAMIC ? " as? " : " as ") + toString(c.targetType) + ")";
        }
        default: return "…";
    }
}

std::string TypeResolver::lentTypeSpelling(const Expr& lender) {
    const TypeRefReference* lent = lentBorrow(lender);
    TypeRef inner = lent->inner;
    Expr value = lender;
    while (const ExprGrouping* grouping = as<ExprGrouping>(value)) value = grouping->expr;
    if (const ExprCall* call = as<ExprCall>(value)) {
        const FunctionSymbol* func = table.lookupFunction(call->callee);
        const std::vector<TypeRef>& args = !call->typeArgs.empty() || !call->inferredTypeArgs ? call->typeArgs : *call->inferredTypeArgs;
        if (func && !func->typeParams.empty() && args.size() == func->typeParams.size()) {
            Bindings bound;
            for (size_t i = 0; i < args.size(); i++) bound.set(func->typeParams[i], {args[i]});
            inner = substituteTypeParams(inner, bound);
        }
    }
    return unqualified(inner) + (lent->kind == RefKind::MUTABLE ? "!" : "&");
}

IrType TypeResolver::storedPlaceType(const Expr& value) {
    switch (value.kind()) {
        case ExprKind::Identifier: {
            const VariableSymbol* variable = table.lookupVariable(cast<ExprIdentifier>(value).name);
            return variable ? variable->type : IrType{};
        }
        case ExprKind::Member: {
            const ExprMember& member = cast<ExprMember>(value);
            const IrTypeNamed* named = irAs<IrTypeNamed>(storedPlaceType(member.target));
            const StructType* structType = named ? table.lookupStruct(named->name) : nullptr;
            if (!structType) return IrType{};
            for (const StructField& field : structType->fields) {
                if (field.name == member.name) return fieldTypeIn(*structType, *named, field);
            }
            return IrType{};
        }
        case ExprKind::Index: {
            const IrTypeArray* array = irAs<IrTypeArray>(storedPlaceType(cast<ExprIndex>(value).target));
            if (array) return array->element;
            [[fallthrough]];
        }
        // A place inside what the call was given.
        case ExprKind::Call:
        case ExprKind::MethodCall: {
            auto found = lentTypes.find(nodeId(value));
            return found == lentTypes.end() ? IrType{} : found->second;
        }
        case ExprKind::Inject: return isInstance(value) ? make(arena, IrTypeNamed{cast<ExprInject>(value).typeName}) : IrType{};
        case ExprKind::Grouping: return storedPlaceType(cast<ExprGrouping>(value).expr);
        case ExprKind::Deref: {
            const IrTypePointer* pointer = irAs<IrTypePointer>(storedPlaceType(cast<ExprDeref>(value).target));
            return pointer ? pointer->inner : IrType{};
        }
        default: return IrType{};
    }
}

bool TypeResolver::isComputedMember(const ExprMember& member) {
    const IrTypeNamed* target = irAs<IrTypeNamed>(storedPlaceType(member.target));
    if (!target) return false;
    const StructType* pack = table.lookupStruct(target->name);
    if (!pack) return table.lookupSpec(target->name) != nullptr;
    return std::none_of(pack->fields.begin(), pack->fields.end(), [&](const StructField& f) { return f.name == member.name; });
}

std::string TypeResolver::borrowSpelling(const Expr& value) {
    switch (value.kind()) {
        case ExprKind::InferredMember: return ownedPlaceSpelling(value).value_or("…");
        case ExprKind::Identifier: return cast<ExprIdentifier>(value).name;
        case ExprKind::Member: {
            const ExprMember& member = cast<ExprMember>(value);
            return borrowSpelling(member.target) + "." + member.name;
        }
        case ExprKind::Index: {
            const ExprIndex& index = cast<ExprIndex>(value);
            std::string shownIndex = "…";
            if (const ExprIdentifier* id = as<ExprIdentifier>(index.index)) {
                shownIndex = id->name;
            } else if (const ExprIntLiteral* literal = as<ExprIntLiteral>(index.index)) {
                shownIndex = str(literal->value);
            }
            return borrowSpelling(index.target) + "[" + shownIndex + "]";
        }
        case ExprKind::Grouping: return borrowSpelling(cast<ExprGrouping>(value).expr);
        // `holder.boxOf().value`: what a call lends is named by the call.
        case ExprKind::Call:
        case ExprKind::MethodCall:
        case ExprKind::Cast: return lentBorrow(value) ? lentSpelling(value) : "…";
        case ExprKind::Deref: return borrowSpelling(cast<ExprDeref>(value).target) + ".*";
        default: return "…";
    }
}

void TypeResolver::checkOnlyShown(const Expr& value, const TypeRef& declared, const std::string& name, int32_t line) {
    if (const ExprGrouping* grouping = as<ExprGrouping>(value)) return checkOnlyShown(grouping->expr, declared, name, line);
    if (const ExprIfExpr* choice = as<ExprIfExpr>(value)) {
        checkOnlyShown(choice->thenExpr, declared, name, line);
        return checkOnlyShown(choice->elseExpr, declared, name, line);
    }
    if (const ExprNullCoalesce* coalesce = as<ExprNullCoalesce>(value)) {
        checkOnlyShown(coalesce->left, declared, name, line);
        return checkOnlyShown(coalesce->right, declared, name, line);
    }
    if (const ExprCatchExpr* caught = as<ExprCatchExpr>(value)) {
        checkOnlyShown(caught->expr, declared, name, line);
        return checkOnlyShown(caught->fallback, declared, name, line);
    }
    bool called = is<ExprCall>(value) || is<ExprMethodCall>(value);
    if ((!called && !is<ExprArrayLiteral>(value)) || lentIfThere(value)) return;
    IrType type = resolveExpr(value);
    const IrTypeNullable* optional = irAs<IrTypeNullable>(type);
    const IrType& made = optional ? optional->inner : type;
    const IrTypeNamed* named = irAs<IrTypeNamed>(made);
    if (!irIs<IrTypeArray>(made) && !(named && table.lookupStruct(named->name))) return;
    TypeRef owning = lentOrNone(declared)->inner;
    errors.push_back("line " + str(line) + ": cannot store " + (called ? "'" + lentSpelling(value) + "'" : std::string("a new array")) + " in '" + name +
                     "' - '" + unqualified(declared) + "' only shows a value, and nothing would own this one; declare '" + name + ": " + unqualified(owning) +
                     "?' to own it, or name the value first and borrow it with '.&'");
}

bool TypeResolver::rootIsBorrowed(const std::string& spelling) {
    std::string root = substringBefore(substringBefore(spelling, "."), "[");
    const VariableSymbol* variable = table.lookupVariable(root);
    if (!variable) return false;
    // `p: T&?` holds a borrow or nothing.
    const TypeRefNullable* optional = as<TypeRefNullable>(variable->declaredRef);
    if (optional && is<TypeRefReference>(optional->inner)) return true;
    return borrowedNames.contains(root) || variable->sharedBorrow || variable->shownPlace;
}

}  // namespace azora
