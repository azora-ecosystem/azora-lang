// Which spec parameters a function only looks at. A pack given to a parameter
// of spec type is seen through a view the call site makes: the pack's type id
// and its address. So is one given to a type parameter's erased slot where the
// call binds the type parameter to a spec. A callee that only calls members
// through the view is done with it when it returns, and the call site takes it
// back then; one that may keep it, hand it back or read it later keeps it. The
// answer is conservative.
#pragma once

#include "base/ordered.h"
#include "ir/ir.h"

#include <optional>
#include <string>
#include <vector>

namespace azora {

struct SpecViews {
    SpecViews() = default;
    /**
     * [given]: what functions compiled elsewhere only look at, by name - a
     * package interface's functions are declared without their bodies. [open]:
     * the program is packages compiled for any program, which may implement
     * their specs and hand them closures of its own.
     */
    explicit SpecViews(const IrProgram& program, const OrderedMap<std::string, OrderedSet<int32_t>>& given = {}, bool open = false);

    /** Whether [function] only looks at its parameter [index], a spec's. */
    bool looksOnly(const std::string& function, int32_t index) const;

    /** Whether every implementer of [spec] only looks at argument [index] of its member [member]. */
    bool memberLooksOnly(const std::string& spec, const std::string& member, int32_t index) const;

    /** Whether every closure that may be called with a view as its parameter [index] only looks at it. */
    bool closuresLookOnly(int32_t index);

    /** Whether code this program does not show may hand its functions closures, or be handed its own. */
    bool closuresOpen() const { return openClosures; }

    /** The spec parameters [function] only looks at; none for a function without one. */
    std::optional<OrderedSet<int32_t>> lookedAt(const std::string& function) const;

private:
    struct Looker;

    OrderedSet<std::string> specs;
    /** The packs and enums: every other name a type has is a spec's or a type parameter's. */
    OrderedSet<std::string> otherTypes;
    /** Function -> its spec parameters it only looks at. */
    OrderedMap<std::string, OrderedSet<int32_t>> looked;
    /** Spec -> member -> the functions that implement it. */
    OrderedMap<std::string, OrderedMap<std::string, OrderedSet<std::string>>> members;
    /** The functions [looked] still has answers to check for. */
    std::vector<const IrFunction*> functions;
    /** Every function's, test's and global's statements. */
    std::vector<IrStmt> code;
    /** Every closure in [code], once a call through one is asked about. */
    std::optional<std::vector<const IrExprLambda*>> closures;
    /** The closure parameters some closure may keep. */
    OrderedSet<int32_t> closuresKeep;
    /** Code this program does not show may implement its specs, or make closures. */
    bool openMembers = false;
    bool openClosures = false;

    /** Whether [type] is a spec, or an optional one. */
    bool isSpec(const IrType& type) const;
    /** Whether a closure's parameter of [type] may be given a view: a spec's, or one written for any type (`T`). */
    bool mayBeSpec(const IrType& type) const;
    /** Takes back every answer that does not hold, until all that are left do. */
    void settle();
};

}  // namespace azora
