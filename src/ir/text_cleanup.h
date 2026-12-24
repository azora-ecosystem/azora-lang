// Frees the text a program builds once nothing can look at it any more.
//
// A `String` is `Copy`, so its pointer may be shared by every name, field and
// element it was copied to, and nothing says which of them owns it. Text no one
// else can hold needs no owner, and this pass finds where that is so:
//
// - text built for a call that only reads it goes when the call returns, and
//   text built to be compared or measured once it was;
// - a function whose every result is built for its caller, or a constant, gives
//   its text away: the caller treats a call to it as text it built itself;
// - a local that alone holds the text built for it frees it at every way out of
//   its block, and when it is given other text. Where such a local is changed,
//   a place that keeps what it held is given a copy.
//
// A constant is text nobody may free. Where one can stand beside built text -
// `if n == 0 then "none" else "${n}"` - it is told apart when the program runs,
// by its address (see the code generators), so nothing is copied to tell.
//
// The code generators run this over the program they are given: only there is
// it settled which expressions still build text, the optimizer having folded
// the constant ones into literals.
#pragma once

#include "base/arena.h"
#include "base/ordered.h"
#include "ir/ir.h"

#include <string>

namespace azora {
namespace TextCleanup {

/** The call, taking a value, that frees its text; a constant, or none, stays. */
inline const char* const FREE_TEXT = "__freeText";
/** The call that answers text of its own like the one it is given: a copy, or that very text when it is a constant. */
inline const char* const COPY_TEXT = "__copyText";
/** The mark around text built for the operation it is an operand of, which frees it once done. */
inline const char* const LENT_TEXT = "__lentText";

/** What a function's code tells its callers about text, by function. A package interface's functions are given these. */
struct Facts {
    /** The parameters, a `String`'s or a type parameter's, whose text it only reads. */
    OrderedMap<std::string, OrderedSet<int32_t>> reads;
    /** The functions whose every result is text built for the caller, or a constant. */
    OrderedSet<std::string> gives;
    /** Those of them that build any. */
    OrderedSet<std::string> makes;
};

struct Lowered {
    IrProgram program;
    Facts facts;
};

/**
 * [program] freeing the text it builds. What cannot be shown to be nobody
 * else's is left as it is: text may then leak, and is never freed too early. A
 * `throw`, and a failing call, leave a block without the free. [given]: what is
 * known of the functions compiled before. [open]: the program is packages
 * alone, and more implementers of its specs may come.
 */
Lowered lower(Arena& arena, const IrProgram& program, const Facts& given = {}, bool open = false);

/** Whether [expr] always evaluates to a string built there and then, which no one else holds. */
bool buildsText(const IrExpr& expr);

/** Whether [expr], in a program lowered here, is text no one else holds: built there and then, or a constant. */
bool looseText(const IrExpr& expr);

}  // namespace TextCleanup
}  // namespace azora
