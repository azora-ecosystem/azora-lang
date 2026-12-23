// The expansion of one call that is given an `inline` block.
#pragma once

#include "base/arena.h"
#include "base/ordered.h"
#include "frontend/ast.h"
#include "semantic/symbol_table.h"

#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

namespace azora {
namespace InlineCallables {

/** Whether [p] is an `inline` parameter: one whose block runs where it is written. */
bool isInlineParam(const Param& p);

/** The names a body gives a meaning to, and the names it reads from around it. */
struct BodyNames {
    /** Bindings, loop variables, `catch` names, lambda parameters and names a `when` pattern binds. */
    std::unordered_set<std::string> declared;
    /** The bindings written `fin`, which keep the value they are given. */
    std::unordered_set<std::string> fixed;
    /** Every name the body mentions: reads, writes and bare calls. */
    std::unordered_set<std::string> mentioned;
    /** Whether the body reaches a scope by counting (`up.x`), which nesting it deeper would change. */
    bool countsScopes = false;
    /** Whether the body makes a closure of its own. */
    bool makesClosures = false;

    static BodyNames of(Arena& arena, const std::vector<Stmt>& body);
};

/** What an expansion needs to know about the function the call is written in. */
struct EnclosingFunction {
    /** Names with a meaning there: its parameters and everything its body declares. */
    std::unordered_set<std::string> declared;
    /** The number of the next expansion, so the names each one makes are its own. */
    int32_t next = 0;
};

/** A call to expand: its receiver (null for a free function), its arguments as written, and where it is. */
struct InlineCall {
    Expr receiver;
    const std::vector<Expr>& args;
    int32_t line = 0;
    int32_t column = 0;
};

/**
 * The statements [call] of [callee] stands for, or none when expanding it
 * could mean something else than calling it:
 *
 * - the receiver and every argument are evaluated once, before the body;
 * - a borrowed parameter is the caller's own place, never a copy of it;
 * - the member's locals get names of their own, and a name the member reads
 *   from its module is never taken by one of the caller's;
 * - `return` and `continue` leave the block, `break` leaves the call.
 *
 * [body] is the callee's body and [names] its names. [properties] holds the
 * name of every property in the program: reading one is a call, not a place.
 */
std::optional<std::vector<Stmt>> expand(Arena& arena, SymbolTable& table, const FuncDecl& callee, const std::vector<Stmt>& body,
                                        const BodyNames& names, const InlineCall& call, EnclosingFunction& enclosing,
                                        const std::unordered_set<std::string>& properties);

}  // namespace InlineCallables
}  // namespace azora
