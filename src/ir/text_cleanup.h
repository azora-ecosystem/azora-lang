// Gives every text a program keeps its owners, and frees it when the last one
// lets it go.
//
// A `String` is `Copy`, and a copy of one is the same text: its pointer. So a
// text counts who has it, and this pass writes where the count changes:
//
// - a place that keeps a text - a field, an element, a part of a tuple, a
//   closure's capture, a global - is given an owner of its own: text built for
//   it as it is, and any other with one owner more (`__keepText`). What the
//   place held before goes when it is given another, and with what it is in;
// - what a function answers with is its caller's. Only one that returns a
//   borrow (`String&`) shows a text that stays someone else's;
// - an argument is lent. The caller has the text until the call returns, and
//   frees one built for it then;
// - a local has an owner where it was given built text, is given another later,
//   or shows a place something may write to while the local is still looked at.
//   Any other local is one more name for a text that outlives it.
//
// A constant is text nobody frees: its address says so when the program runs
// (see the code generators), and it is given and let go like any other.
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

/** The call, taking a value, that takes one owner from its text and frees it with the last; a constant, or none, stays. */
inline const char* const FREE_TEXT = "__freeText";
/** The call that answers the text it is given with one owner more, for a place that keeps it. */
inline const char* const KEEP_TEXT = "__keepText";
/** The mark around text made for the operation it is an operand of, which frees it once done. */
inline const char* const LENT_TEXT = "__lentText";
/** `__copyText(text)`: a new text of the same characters, for one whose memory is a foreign host's. */
inline const char* const COPY_TEXT = "__copyText";

/** What a function's code tells its callers about text. A package interface's functions are given these. */
struct Facts {
    /** The functions that let go of no text but their own: one read from a place is still there when they return. */
    OrderedSet<std::string> quiet;
};

struct Lowered {
    IrProgram program;
    Facts facts;
};

/**
 * [program] counting the owners of its text. [given]: what is known of the
 * functions compiled before. [open]: the program is packages alone, and more
 * implementers of its specs may come.
 */
Lowered lower(Arena& arena, const IrProgram& program, const Facts& given = {}, bool open = false);

/** Whether a value of [type] is a text's address, or none: a `String` or a `String?`. */
bool isText(const IrType& type);
bool isText(const IrExpr& expr);

/** Whether [expr] is a text, seen as the value of a type parameter or not. */
bool holdsText(const IrExpr& expr);

/** Whether [expr] always evaluates to a string built there and then, which no one else holds. */
bool buildsText(const IrExpr& expr);

/** Whether [expr], in a program lowered here, is text made for whoever asks: built there and then, a call's answer, or a constant beside one. */
bool looseText(const IrExpr& expr);

}  // namespace TextCleanup
}  // namespace azora
