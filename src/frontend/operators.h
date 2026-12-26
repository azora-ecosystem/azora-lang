// The spec each operator is a member of, and what a declaration outside that
// spec's implementation is told.
#pragma once

#include <string>

namespace azora {

namespace Operators {

/** Whether a member is an operator, `oper` and its symbol: `oper+`, and not a method called `operate`. */
bool isMember(const std::string& name);

/** The operator as authors write it: `oper[]=` for the member `oper[]=@Int`. */
std::string written(const std::string& member);

/** Refuses the operator [member] of [type] where it was declared, and says where it belongs. */
std::string misplaced(const std::string& member, const std::string& type, bool isBridge);

/** Refuses the operator [member] in an implementation of [contract] for [type], which has no such member. */
std::string foreign(const std::string& member, const std::string& contract, const std::string& type);

}  // namespace Operators

}  // namespace azora
