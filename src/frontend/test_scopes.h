// What is written for tests alone: `test "…" { … }` and what a `test scope { … }` declares.
#pragma once

#include "frontend/ast.h"

namespace azora {

/** The line [item] starts on. */
int32_t lineOf(const TopLevel& item);

/** Why [name], spelled as in the program and declared in a `test scope` with this [reach], cannot be used where it is. */
std::string onlyForTests(const std::string& name, Reach reach);

/** Whether [item] is written inside a `test scope` of [program], the file it was parsed from. */
bool isInTestScope(const Program& program, const TopLevel& item);

/**
 * [program], one parsed file, without its tests and without what its test scopes declare.
 *
 * [shared] keeps what a scope with a wider reach (`exposed test scope`, `protected test scope`) declares, for the tests
 * of the files that use this one.
 */
Program withoutTests(const Program& program, bool shared = false);

}  // namespace azora
