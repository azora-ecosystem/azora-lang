// What the `defer`s of a function need in compiled code. They run as the function ends, the last one reached first, each with the
// variables as the turn of the loop that reached it left them.
#pragma once

#include "base/ordered.h"
#include "ir/ir.h"

#include <string>
#include <vector>

namespace azora {
namespace Deferred {

/** A variable of a turn that a `defer` looks at when its loop may be past that turn. */
struct Kept {
    std::string name;
    IrType type;
    bool lazy = false;
};

/** A loop with a `defer` in it. */
struct Loop {
    /** The body of the loop's statement, which stands for the loop. */
    const std::vector<IrStmt>* body = nullptr;
    /** Whether one of its `defer`s waits for the function's end, so what a turn left must be there then. */
    bool looksBack = false;
    std::vector<Kept> kept;
    /** The `defer`s in it, by their places in the plan. */
    OrderedSet<int32_t> defers;
};

struct Plan {
    /** The function's `defer`s, in source order. */
    std::vector<const IrStmtDefer*> all;
    std::vector<Loop> loops;
    /**
     * Whether the function lists what it reaches: each `defer`, and what the kept variables held as each turn ended. It does where
     * a loop looks back; elsewhere counting how often each `defer` was reached is enough.
     */
    bool listed = false;

    /** The place of [stmt] in [all], or -1. */
    int32_t indexOf(const IrStmtDefer& stmt) const;
    /** The place in [loops] of the loop whose body is [body], or -1. */
    int32_t loopOf(const std::vector<IrStmt>& body) const;
};

Plan planOf(const std::vector<IrStmt>& body);

/** The `defer`s in [body], in source order. */
std::vector<const IrStmtDefer*> in(const std::vector<IrStmt>& body);

}  // namespace Deferred
}  // namespace azora
