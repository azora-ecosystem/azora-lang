// Repeated implementations share a written member name. The first spec
// argument selects a concrete member and its dispatch slot through a view.
#pragma once

#include "base/text.h"
#include "semantic/comparison_dispatch.h"

namespace azora::SpecMembers {

inline bool overloaded(const SymbolTable& table, const std::string& owner, const std::string& member) {
    if (const auto* methods = table.methods.get(owner)) {
        for (const auto& entry : *methods) {
            if (startsWith(entry.first, member + "@")) return true;
        }
    }
    return false;
}

inline std::string viewMember(const SymbolTable& table, const IrTypeNamed& view, const std::string& member) {
    if (view.args.empty()) return member;
    std::string selected = member + "@" + toString(view.args.front());
    for (const auto& impl : table.allConformances()) {
        if (impl.contractName == view.name && !table.lookupMethod(impl.typeName, member) && table.lookupMethod(impl.typeName, selected)) return selected;
    }
    return member;
}

}  // namespace azora::SpecMembers
