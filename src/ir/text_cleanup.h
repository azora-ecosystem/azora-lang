// Frees the text a local holds when the block that declares it is left.
//
// A `String` is `Copy`, so its pointer may be shared by every name, field and
// element it was copied to, and nothing says which of them owns it. One case
// needs no owner: a local whose initializer always builds a new string (a
// template, a concatenation) and which is only ever read where nothing keeps
// it. No one else can hold that string, so it goes with the local.
//
// The code generators run this over the program they are given: only there is
// it settled which initializers still build text, the optimizer having folded
// the constant ones into literals, which nobody may free.
#pragma once

#include "base/arena.h"
#include "ir/ir.h"

#include <string>

namespace azora {
namespace TextCleanup {

/** The call, taking the local, that frees the text a local holds. */
inline const char* const FREE_TEXT = "__freeText";

/**
 * [program] with a `__freeText(local)` at every way out of the block of each
 * local that alone holds the text built for it. What cannot be shown to be so
 * is left as it is: text may then leak, and is never freed too early. A
 * `throw`, and a failing call, leave the block without the free.
 */
IrProgram lower(Arena& arena, const IrProgram& program);

/** Whether [expr] always evaluates to a string built there and then, which no one else holds. */
bool buildsText(const IrExpr& expr);

}  // namespace TextCleanup
}  // namespace azora
