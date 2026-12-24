// TypeResolver: what has been given away, on every way through the code.
//
// `take x` leaves nothing in `x`. After an `if`, a `when` or a loop that is so when any way through it that goes on took it, for
// nobody knows which way ran; a way that returns, or fails, takes nothing from what follows. A `break` carries what is moved
// behind its loop, a `continue` to the loop's next turn, where a value that is gone would be used again.
#include "semantic/type_resolver.h"

#include "base/collections.h"
#include "base/text.h"

#include <algorithm>
#include <utility>

namespace azora {

namespace {

void addEarlier(OrderedMap<std::string, int32_t>& into, const std::string& name, int32_t line) {
    const int32_t* known = into.get(name);
    if (!known || line < *known) into.set(name, line);
}

}  // namespace

TypeResolver::Branch TypeResolver::inBranch(const std::function<void()>& body, std::optional<int32_t> outer) {
    int32_t depth = outer.value_or(table.scopeDepth() - 1);
    OrderedMap<std::string, int32_t> before = movedBindings;
    OrderedSet<std::string> emptiedBefore = emptiedArrays;
    bool endsBefore = std::exchange(pathEnds, false);
    Branch branch;
    branch.ended = endedIn(body);
    branch.ends = std::exchange(pathEnds, endsBefore);
    for (const auto& [name, line] : movedBindings) {
        const int32_t* scope = movedScopes.get(name);
        if (!before.contains(name) && scope && *scope < depth) branch.moved.set(name, line);
    }
    movedBindings = std::move(before);
    for (const std::string& name : emptiedArrays) {
        if (branch.moved.contains(name)) emptiedBefore.add(name);
    }
    emptiedArrays = std::move(emptiedBefore);
    return branch;
}

void TypeResolver::goOnFrom(const std::vector<Branch>& branches, bool all) {
    for (const Branch& branch : branches) {
        if (branch.ends) continue;
        for (const auto& [name, line] : branch.moved) addEarlier(movedBindings, name, line);
        endBorrows(branch.ended, held.ended);
    }
    if (all && std::all_of(branches.begin(), branches.end(), [](const Branch& b) { return b.ends; })) pathEnds = true;
}

void TypeResolver::jumps(bool leaves, const std::optional<std::string>& label) {
    pathEnds = true;
    for (size_t i = openLoops.size(); i-- > 0;) {
        OpenLoop& loop = openLoops[i];
        if (label && loop.label != label) continue;
        for (const auto& [name, line] : movedBindings) addEarlier(leaves ? loop.left : loop.again, name, line);
        endBorrows(held.ended, leaves ? loop.endedLeft : loop.endedAgain);
        return;
    }
}

OrderedMap<std::string, int32_t> TypeResolver::inLoop(const std::optional<std::string>& label, const std::function<void()>& body,
                                                      const Expr& condition /*= Expr{}*/) {
    int32_t outer = table.scopeDepth() - 1;
    size_t lambda = openLambdas.size();
    if (lambda > 0) {
        openLambdas.back().loops++;
        if (label) openLambdas.back().labels.push_back(*label);
    }
    openLoops.push_back({label, {}, {}, {}, {}});
    held.uses.emplace_back();
    noteHeldUses(condition);
    // The scope of the loop's own variable is part of the body: what is moved of it is asked for by name.
    Branch turn = inBranch(body, outer + 1);
    OpenLoop loop = std::move(openLoops.back());
    openLoops.pop_back();
    HeldUses uses = std::move(held.uses.back());
    held.uses.pop_back();
    if (!turn.ends) endBorrows(turn.ended, loop.endedAgain);
    checkNextTurn(loop.endedAgain, uses, outer);
    endBorrows(loop.endedAgain, held.ended);
    endBorrows(loop.endedLeft, held.ended);
    if (lambda > 0) {
        openLambdas[lambda - 1].loops--;
        if (label) openLambdas[lambda - 1].labels.pop_back();
    }
    OrderedMap<std::string, int32_t> again = std::move(loop.again);
    if (!turn.ends) {
        for (const auto& [name, line] : turn.moved) addEarlier(again, name, line);
    }
    auto isOuter = [&](const std::string& name) {
        const int32_t* scope = movedScopes.get(name);
        return !movedBindings.contains(name) && scope && *scope < outer;
    };
    for (const auto& [name, line] : again) {
        if (!isOuter(name)) continue;
        errors.push_back("line " + str(line) + ": '" + name +
                         "' is moved inside a loop, so the next iteration would use a value that is gone; move it after the loop, or create an "
                         "independent value with '" +
                         name + ".clone()'");
    }
    OrderedMap<std::string, int32_t> moved = again;
    for (const auto& [name, line] : loop.left) {
        addEarlier(moved, name, line);
        if (isOuter(name) && !again.contains(name)) movedBindings.set(name, line);
    }
    return moved;
}

void TypeResolver::walking(const Expr& walked, const std::string& row, const IrType& element, int32_t line,
                           const std::function<OrderedMap<std::string, int32_t>()>& body) {
    std::vector<std::vector<std::string>> places = borrowedPlaces(walked);
    // An element picked by a position known only when it runs may be another one than the one changed.
    bool known = places.size() == 1 && std::find(places[0].begin(), places[0].end(), "[]") == places[0].end();
    std::optional<std::string> path = movablePath(walked);
    std::optional<std::string> root = path ? std::optional<std::string>(substringBefore(*path, ".")) : std::nullopt;
    if (known) {
        WalkedArray entry{places[0], table.lookupVariable(places[0][0]), line, openLambdas.size(), leavingBlocks};
        entry.row = table.lookupVariable(row);
        walkedArrays.push_back(std::move(entry));
    }
    OrderedMap<std::string, int32_t> moved = body();
    if (!known) return;
    WalkedArray entry = std::move(walkedArrays.back());
    walkedArrays.pop_back();
    if (entry.mended || !path || !leavesItsPlace(element)) return;
    // The array is as long as it was, with nothing where what was taken stood.
    if (entry.taken && entry.returns && borrowedNames.contains(*root)) {
        errors.push_back("line " + str(entry.taken) + ": the loop takes elements of '" + *path +
                         "', which this function only borrows, and may return before it is whole again; take them out with 'removeAt', or walk '" +
                         *path + ".clone()'");
    } else if (moved.contains(row)) {
        markMoved(*path, *root, line);
        emptiedArrays.add(*path);
    }
}

int32_t TypeResolver::takenOf(const std::string& row, const std::function<void()>& body) {
    WalkedArray entry;  // of no place: nothing the body does changes it
    entry.row = table.lookupVariable(row);
    walkedArrays.push_back(std::move(entry));
    body();
    int32_t taken = walkedArrays.back().taken;
    walkedArrays.pop_back();
    return taken;
}

bool TypeResolver::leavesItsPlace(const IrType& type) {
    return irIs<IrTypeArray>(type) || irIs<IrTypeSet>(type) || irIs<IrTypeMap>(type) || irIs<IrTypeTuple>(type) || irIs<IrTypeNamed>(type);
}

void TypeResolver::markMoved(const std::string& place, const std::string& root, int32_t line) {
    movedBindings.set(place, line);
    movedScopes.set(place, table.variableScopeIndex(root).value_or(0));
    emptiedArrays.remove(place);
    if (walkedArrays.empty() || place != root) return;
    const VariableSymbol* variable = table.lookupVariable(root);
    for (WalkedArray& walked : walkedArrays) {
        if (walked.row == variable && !walked.taken) walked.taken = line;
    }
}

void TypeResolver::recordMove(const Expr& target, int32_t line) {
    if (std::optional<std::string> name = movableRootName(target)) markMoved(*name, *name, line);
}

void TypeResolver::placeRestored(const std::string& name) {
    movedBindings.remove(name);
    emptiedArrays.remove(name);
}

void TypeResolver::checkBorrowedArraysWhole(const OrderedSet<std::string>& borrowed) {
    OrderedSet<std::string> others;
    for (const std::string& name : emptiedArrays) {
        if (!borrowed.contains(substringBefore(name, "."))) {
            others.add(name);
            continue;
        }
        const int32_t* line = movedBindings.get(name);
        if (!line) continue;
        errors.push_back("line " + str(*line) + ": the loop takes the elements of '" + name + "', which this function only borrows; empty it with '" + name +
                         ".clear()' or give it a new value after the loop, or walk '" + name + ".clone()'");
    }
    emptiedArrays = std::move(others);
}

void TypeResolver::checkNotMoved(const std::string& name, int32_t line) {
    const int32_t* movedAt = movedBindings.get(name);
    if (!movedAt) return;
    // `[take s] { … s … }` - inside the closure, `s` is the closure's own
    // binding, not the one the move emptied. Only the outer name is stale.
    if (isBoundInsideCurrentLambda(name)) return;
    if (emptiedArrays.contains(name)) {
        errors.push_back("line " + str(line) + ": the loop at line " + str(*movedAt) + " took the elements of '" + name + "'; empty it with '" + name +
                         ".clear()' or give it a new value before using it again, or walk '" + name + ".clone()'");
        return;
    }
    errors.push_back("line " + str(line) + ": use of taken value '" + name + "' - its ownership transferred at line " + str(*movedAt) + "; use '" + name +
                     ".clone()' instead when both owners need a value");
}

}  // namespace azora
