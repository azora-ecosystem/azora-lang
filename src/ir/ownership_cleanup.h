// Frees what each function and test owns -
// owned bindings at every exit, replaced values on assignment, temporaries
// after the calls they were lent to - and works out, by function, which
// parameters it keeps or hands back and whether its results are new.
#pragma once

#include "base/arena.h"
#include "base/ordered.h"
#include "ir/ir.h"
#include "ir/spec_views.h"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace azora {
namespace OwnershipCleanup {

/**
 * What a function's code tells its callers about ownership, by function: the
 * parameters it keeps, those it hands back, and whether its results are new
 * allocations (fresh), or those or a parameter handed back (passing). A
 * package interface's functions are given these.
 */
struct Facts {
    OrderedMap<std::string, OrderedSet<int32_t>> kept;
    OrderedMap<std::string, OrderedSet<int32_t>> returned;
    OrderedSet<std::string> fresh;
    /** Functions whose every result is new or one of the parameters they hand back. */
    OrderedSet<std::string> passing;
};

/**
 * The type parameter, an index into [typeParams], whose values a field of
 * generic shape [shape] holds itself: `T`, and the slots of a `T^` or an
 * `Array<T>`. Generic code lets such a value go when it overwrites the field
 * or a slot, and destroys it through the instance's drop descriptor. A `T?`
 * field is not one yet: what generic code lets go of there is not destroyed.
 */
std::optional<size_t> storedParameter(const IrType& shape, const std::vector<std::string>& typeParams);

/**
 * The hidden `Int` field holding the drop descriptor of [param]'s type
 * argument: one more than its witness descriptor, or 0 where the code that
 * built the instance did not know it. Only the IR layout has it.
 */
std::string dropField(const std::string& param);

/**
 * [views]: which spec parameters of [program]'s functions are only looked at.
 * [lendsPart]: whether a function returns a tuple whose part at an index is a borrow.
 */
IrProgram lower(Arena& arena, const IrProgram& program, SpecViews& views, const std::function<bool(const std::string&)>& returnsBorrow,
                const std::function<bool(const std::string&, size_t)>& lendsPart,
                const std::function<bool(const IrType&)>& transferredByValue, const std::function<bool(const IrType&)>& copied,
                const std::function<bool(const std::string&)>& variadic, const Facts& given,
                const std::function<void(const Facts&)>& report);

}  // namespace OwnershipCleanup
}  // namespace azora
