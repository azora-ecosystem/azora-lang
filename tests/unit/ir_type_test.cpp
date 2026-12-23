// A const generic argument selects a layout, so it belongs to a type's
// identity. A type argument still erases, and two references to one pack stay
// the same type.
#include "unit.h"

#include "frontend/ast.h"
#include "ir/ir_type.h"

using namespace azora;

namespace {

Arena arena;

TypeRef named(const std::string& name, std::vector<TypeRef> args = {}) {
    TypeRefNamed ref;
    ref.name = name;
    ref.args = std::move(args);
    return TypeRef(make(arena, std::move(ref)));
}

TypeRef constant(int64_t value) {
    TypeRefConst ref;
    ref.value = value;
    return TypeRef(make(arena, std::move(ref)));
}

IrType resolved(const TypeRef& ref) { return IrTypes::resolve(arena, ref); }

/** `Vec<Int, size>`, or `Vec<Int, N>` without one. */
IrType vec(std::optional<int64_t> size) { return resolved(named("Vec", {named("Int"), size ? constant(*size) : named("N")})); }

IrType optional(const IrType& inner) { return IrType(make(arena, IrTypeNullable{inner})); }

IrType pair(const IrType& first, const IrType& second) { return IrType(make(arena, IrTypeTuple{{first, second}})); }

}  // namespace

TEST(constArgumentsTellTypesApart) {
    EXPECT(!irEquals(vec(2), vec(3)));
    EXPECT(irEquals(vec(2), vec(2)));
    EXPECT_EQ(irKey(vec(2)), irKey(vec(2)));
    EXPECT_EQ("Vec<_, 2>", toString(vec(2)));
    EXPECT_EQ("Vec<_, 3>", toString(vec(3)));
}

TEST(anAbstractConstArgumentStaysAbstract) {
    // `Vec<Int, N>` has chosen no layout, so it neither renders nor compares as a concrete specialization.
    EXPECT_EQ("Vec", toString(vec(std::nullopt)));
    EXPECT(!irEquals(vec(std::nullopt), vec(2)));
    EXPECT(irEquals(vec(std::nullopt), vec(std::nullopt)));
}

TEST(typeArgumentsStillErase) {
    EXPECT(irEquals(resolved(named("Box")), resolved(named("Box", {named("Double")}))));
}

TEST(nestedConstGenericsKeepTheirOwnIdentity) {
    auto holder = [](int64_t size) { return resolved(named("Holder", {named("Vec", {named("Int"), constant(size)})})); };
    // The outer type has no const argument of its own, so it stays nominal.
    EXPECT(irEquals(holder(2), holder(3)));
    // The nested application keeps its own distinct identity.
    const IrType inner2 = irCast<IrTypeNamed>(holder(2)).args.at(0);
    const IrType inner3 = irCast<IrTypeNamed>(holder(3)).args.at(0);
    EXPECT(!irEquals(inner2, inner3));
    EXPECT_EQ("Vec<_, 2>", toString(inner2));
}

// What crosses an erased slot of eight bytes in a heap cell: an optional whose
// null is no address, and a value wider than the slot.
TEST(anOptionalWithoutANullAddressCrossesInACell) {
    IrType flagged = optional(IrTypes::intType());
    IrType address = optional(IrTypes::string());
    EXPECT(IrTypes::optionalInCell(flagged));
    EXPECT(!IrTypes::optionalInCell(address));
    EXPECT(!IrTypes::optionalInCell(IrTypes::intType()));
}

// Two tuples share a layout where each part keeps a flag beside its slot in
// both or in neither.
TEST(tuplesShareALayoutPartByPart) {
    IrType number = IrTypes::intType();
    IrType flagged = optional(number);
    IrType address = optional(IrTypes::string());
    IrType erased = IrTypes::any();
    EXPECT(IrTypes::sameTupleSlots(pair(number, number), pair(erased, erased)));
    EXPECT(IrTypes::sameTupleSlots(pair(flagged, number), pair(optional(erased), erased)));
    EXPECT(IrTypes::sameTupleSlots(pair(address, number), pair(erased, erased)));
    EXPECT(!IrTypes::sameTupleSlots(pair(flagged, number), pair(erased, erased)));
    EXPECT(!IrTypes::sameTupleSlots(pair(address, number), pair(optional(erased), erased)));
}
