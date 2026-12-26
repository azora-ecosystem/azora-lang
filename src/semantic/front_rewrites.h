// Small program rewrites that run between injection and analysis:
// scope-qualified impl targets, spec defaults, derived casts and derived
// displays and aliases of specs, one namespace each.
#pragma once

#include "frontend/ast.h"

namespace azora {

/** Qualify repeated spec members before validating the lifted static functions. */
namespace SpecOverloads {
void qualify(Arena& arena, Program& program);
}

/** Decides what `A::B` means as an implementation target: a scope-qualified type, or a field. */
namespace ScopeQualifiedImplTargets {
Program resolve(Arena& arena, const Program& program);
}

/** Gives an implementation the spec members it did not write, and the return types it left out. */
namespace SpecDefaults {
Program apply(Arena& arena, const Program& program);
}

/**
 * Writes out the bounds an alias of specs stands for: with `typealias
 * FullCast<To> = [Cast<To>, CheckedCast<To>]`, `T: FullCast<Int>` is `T:
 * [Cast<Int>, CheckedCast<Int>]`. The alias itself is nothing more, and goes.
 */
namespace SpecAliases {
Program expand(Arena& arena, const Program& program);
}

/** Gives a cast impl's member the name its target makes unique (`oper as@Fahrenheit`). */
namespace CastDeriver {
Program rewrite(Arena& arena, const Program& program);
}

/** The `String` an interpolated value renders to, for a type that implements `Display`. */
namespace DisplayDeriver {
/** The generated member's name; the IR generator calls it. */
inline const char* const MEMBER = "__displayString";
Program derive(Arena& arena, const Program& program);
}

}  // namespace azora
