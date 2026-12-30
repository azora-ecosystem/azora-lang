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

// Zero means unknown. A borrowed argument explicitly suppresses element
// destruction, even where a backend also knows the concrete storage type.
// Other negative values are -(witness index + 1) for non-owning scalars.
inline constexpr int32_t BORROWED_SLOT = INT32_MIN;

/**
 * The call, taking a witness descriptor and a place, around a `Copy` value of a
 * type parameter given to somebody who may keep it. None is left once lowered:
 * it is `__witness_clone` for whoever does, and the place itself for a call
 * that only looks at it.
 */
inline const char* const WITNESS_COPY = "__witness_copy";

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
    /** Functions whose erased result, a `T` or a `T?`, is always its caller's. */
    OrderedSet<std::string> handed;
};

/**
 * The type parameter, an index into [typeParams], whose values a field of
 * generic shape [shape] holds itself: `T`, `T?`, and the slots of a `T^` or
 * an `Array<T>`. Generic code lets such a value go when it overwrites the
 * field or a slot, and destroys it through the instance's drop descriptor.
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
 */
IrProgram lower(Arena& arena, const IrProgram& program, SpecViews& views, const std::function<bool(const std::string&)>& returnsBorrow,
                const std::function<bool(const IrType&)>& transferredByValue, const std::function<bool(const IrType&)>& copied,
                const std::function<bool(const std::string&)>& variadic, const Facts& given,
                const std::function<void(const Facts&)>& report);

}  // namespace OwnershipCleanup
}  // namespace azora
