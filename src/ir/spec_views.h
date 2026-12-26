// Which spec parameters a function only looks at. A pack given to a parameter
// of spec type is seen through a view the call site makes: the pack's type id
// and its address. So is one given to a type parameter's erased slot where the
// call binds the type parameter to a spec. A callee that only calls members
// through the view is done with it when it returns, and the call site takes it
// back then; one that may keep it, hand it back or read it later keeps it. One
// that is done with it may still have changed what it was given by value: the
// call site then gives it a copy, and its own value stays as it is. The answers
// are conservative.
#pragma once

#include "base/ordered.h"
#include "ir/ir.h"

#include <optional>
#include <string>
#include <vector>

namespace azora {

struct SpecViews {
    /** Answers by function. */
    struct Facts {
        /** The spec parameters it only looks at. */
        OrderedMap<std::string, OrderedSet<int32_t>> looked;
        /** Those of them given by value whose packs it may change. */
        OrderedMap<std::string, OrderedSet<int32_t>> changed;
    };

    SpecViews() = default;
    /**
     * [given]: the answers for functions compiled elsewhere - a package
     * interface's functions are declared without their bodies. [open]:
     * the program is packages compiled for any program, which may implement
     * their specs and hand them closures of its own.
     */
    explicit SpecViews(const IrProgram& program, const Facts& given = {}, bool open = false);

    /** Whether [function] only looks at its parameter [index], a spec's. */
    bool looksOnly(const std::string& function, int32_t index) const;

    /** Whether every implementer of [spec] only looks at argument [index] of its member [member]. */
    bool memberLooksOnly(const std::string& spec, const std::string& member, int32_t index) const;

    /** Whether [function] may change the pack it is given by value as its parameter [index], which it only looks at. */
    bool changes(const std::string& function, int32_t index) const;

    /** The same of argument [index] of [spec]'s member [member], for any implementer. */
    bool memberChanges(const std::string& spec, const std::string& member, int32_t index) const;

    /** Whether every closure that may be called with a view as its parameter [index] only looks at it. */
    bool closuresLookOnly(int32_t index);

    /** Whether code this program does not show may hand its functions closures, or be handed its own. */
    bool closuresOpen() const { return openClosures; }

    /** The answers for every function that has a spec parameter. */
    const Facts& facts() const { return known; }

private:
    struct Looker;

    OrderedSet<std::string> specs;
    /** The packs and enums: every other name a type has is a spec's or a type parameter's. */
    OrderedSet<std::string> otherTypes;
    Facts known;
    /** Spec -> member -> the functions that implement it. */
    OrderedMap<std::string, OrderedMap<std::string, OrderedSet<std::string>>> members;
    /** The functions there are still answers to check for. */
    std::vector<const IrFunction*> functions;
    /** Spec -> its members that may change the value they are called on. */
    OrderedMap<std::string, OrderedSet<std::string>> changing;
    /** Function -> its parameters that borrow a value to change it. */
    OrderedMap<std::string, OrderedSet<int32_t>> borrowing;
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
    /** The functions that implement [member] of [spec]; null where none is known. */
    const OrderedSet<std::string>* implementers(const std::string& spec, const std::string& member) const;
    /** Whether argument [index] of [spec]'s member [member] is borrowed to be changed. */
    bool memberBorrows(const std::string& spec, const std::string& member, int32_t index) const;
    /** Whether calling [member] through a view of [spec] may change the pack. */
    bool mayChange(const IrType& spec, const std::string& member) const;
    /** Whether a closure's parameter of [type] may be given a view: a spec's, or one written for any type (`T`). */
    bool mayBeSpec(const IrType& type) const;
    /** Takes back every answer that does not hold, until all that are left do. */
    void settle();
};

}  // namespace azora
