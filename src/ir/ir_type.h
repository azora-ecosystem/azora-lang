// The IR's resolved types.
//
// As with the AST, IrType is a handle holding a std::variant of pointers to
// one struct per kind (index 0 = none). The kinds without fields
// (String, Bool, …) are process-wide singletons; the rest live in an
// arena. Equality is structural: records compare their fields, and a Named
// type compares its name and its concrete const arguments only (irEquals).
#pragma once

#include "base/arena.h"
#include "frontend/ast.h"

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace azora {

struct IrType;

struct IrTypeInteger {
    int32_t bits = 32;
    bool isSigned = true;
};
struct IrTypeString {};
struct IrTypeBool {};
struct IrTypeUnit {};
struct IrTypeNothing {};
struct IrTypeChar {};
struct IrTypeISize {};
struct IrTypeUSize {};
struct IrTypeDouble {};
struct IrTypeHalf {};
struct IrTypeFloat {};
struct IrTypeQuad {};
struct IrTypeArray;
struct IrTypeMap;
struct IrTypeSet;
struct IrTypeFunction;
struct IrTypeTask;
struct IrTypeTuple;
struct IrTypeVariant;
struct IrTypeNullable;
struct IrTypePointer;
struct IrTypeNamed;
struct IrTypeAny {};
struct IrTypeVector;

enum class IrTypeKind : uint8_t {
    None,
    Integer,
    String,
    Bool,
    Unit,
    Nothing,
    Char,
    ISize,
    USize,
    Double,
    Half,
    Float,
    Quad,
    Array,
    Map,
    Set,
    Function,
    Task,
    Tuple,
    Variant,
    Nullable,
    Pointer,
    Named,
    Any,
    Vector,
};

struct IrType {
    std::variant<std::monostate, IrTypeInteger*, IrTypeString*, IrTypeBool*, IrTypeUnit*, IrTypeNothing*, IrTypeChar*,
                 IrTypeISize*, IrTypeUSize*, IrTypeDouble*, IrTypeHalf*, IrTypeFloat*, IrTypeQuad*, IrTypeArray*,
                 IrTypeMap*, IrTypeSet*, IrTypeFunction*, IrTypeTask*, IrTypeTuple*, IrTypeVariant*, IrTypeNullable*,
                 IrTypePointer*, IrTypeNamed*, IrTypeAny*, IrTypeVector*>
        v;

    IrType() = default;
    IrType(std::nullptr_t) {}
    template <class T>
    IrType(T* node) {
        if (node) v = node;
    }
    explicit operator bool() const { return v.index() != 0; }
    IrTypeKind kind() const { return (IrTypeKind)v.index(); }
};

struct IrTypeArray {
    IrType element;
    /** The compile-time element count when known. */
    std::optional<int64_t> size;
    /** A borrowed element stays its original owner's, even when optional. */
    std::optional<RefKind> lent;
};
struct IrTypeMap {
    IrType key;
    IrType value;
};
struct IrTypeSet {
    IrType element;
};
/** First-class callable type with ordinary and contextual parameters. */
struct IrTypeFunction {
    std::vector<IrType> params;
    IrType ret;
    bool variadic = false;
    std::vector<IrType> receivers;
    CallableKind kind = CallableKind::FUNC;
    bool isEscaping = false;
    bool isInline = false;
    bool isForeign = false;
    /** Indices of the `T!` parameters, the receivers counted after the ordinary ones. */
    OrderedSet<int32_t> exclusive;
    /** Indices of the `T&` parameters and receivers, which cannot be given away or changed. */
    OrderedSet<int32_t> shared;
};
struct IrTypeTask {
    IrType result;
};
struct IrTypeTuple {
    std::vector<IrType> elements;
    /** Borrowed parts by position. A missing position is owned by the tuple. */
    OrderedMap<int32_t, RefKind> lent;

    bool lends(size_t part) const { return lent.contains((int32_t)part); }
};
struct IrTypeVariant {
    std::vector<IrType> elements;
};
struct IrTypeNullable {
    IrType inner;
};
struct IrTypePointer {
    IrType inner;
    bool mutable_ = false;
    /**
     * What a slot of the buffer holds, where that is not an [inner]: a `T^` declared by generic code is allocated and moved by code
     * that knows no `T`, so it keeps erased slots where the type is known too. None where the slots are [inner]s.
     */
    IrType stored = {};

    /** The type a slot is read and written as. */
    const IrType& slot() const { return stored ? stored : inner; }
};
/** A user-declared type, with the type arguments it was written with and the concrete const ones. */
struct IrTypeNamed {
    std::string name;
    std::vector<IrType> args;
    /** Parallel to args: the value of a concrete const argument, none for a type or unbound one. */
    std::vector<std::optional<int64_t>> constArgs;
};

/**
 * A SIMD vector (`std.simd`): [lanes] values of the scalar [element] type,
 * held and operated on as one value - a machine vector register where the
 * target has one. Each shape is a named `bridge pack` (`Float4`, `Double2`),
 * and the compiler keeps one node per shape, named by [name].
 */
struct IrTypeVector {
    const char* name = "";
    IrType element;
    int32_t lanes = 0;
};

/** Kind tests and casts for IrType, as for AST handles. */
template <class K>
bool irIs(const IrType& t) {
    return std::holds_alternative<K*>(t.v);
}
template <class K>
K* irAs(const IrType& t) {
    K* const* node = std::get_if<K*>(&t.v);
    return node ? *node : nullptr;
}
template <class K>
K& irCast(const IrType& t) {
    K* const* node = std::get_if<K*>(&t.v);
    if (node == nullptr) failCast("IrType");
    return **node;
}

namespace IrTypes {
// The `object` kinds.
IrType string();
IrType boolean();
IrType unit();
IrType nothing();
IrType charType();
IrType isize();
IrType usize();
IrType doubleType();
IrType half();
IrType floatType();
IrType quad();
IrType any();

// The named widths (companion `Int`, `UInt`, …).
IrType intType();
IrType uintType();
IrType byteType();
IrType ubyteType();
IrType shortType();
IrType ushortType();
IrType longType();
IrType ulongType();
IrType cent();
IrType ucent();

IrType integer(Arena& arena, int32_t bits, bool isSigned);

/** The name a width has (`Byte`), or none (`Int<7>`). */
const char* namedWidth(int32_t bits, bool isSigned);

/** Type aliases registered by the compiler (cleared per compilation). */
OrderedMap<std::string, TypeRef>& aliases();

/** The primitive type [name] names; fails with IllegalState "Unknown type: name". */
IrType fromName(const std::string& name);
/** Whether [name] is a built-in primitive resolvable via fromName. */
bool isPrimitiveName(const std::string& name);

bool isInteger(const IrType& type);
bool isNumeric(const IrType& type);
bool isFloat(const IrType& type);

/** What an optional holds when it holds something; `T??` is `T?`. */
IrType optionalInner(const IrTypeNullable& type);
/** Whether no value of [type] is the null address: an optional of one is that address, or null. */
bool hasNullNiche(const IrType& type);
/**
 * An optional whose null needs a flag beside the value (`Int?`), which the
 * eight bytes of an erased slot have no room for: the slot holds null, or the
 * address of a heap cell that holds the value.
 */
bool optionalInCell(const IrType& type);
/** Whether a value of [type] crosses an erased slot in a heap cell: one wider than eight bytes, or an [optionalInCell]. */
bool crossesInCell(const IrType& type);
/**
 * Whether code that reads a tuple as [read] finds each part where [held], the
 * type it was built at, puts it. A part takes an erased slot, but for an
 * optional whose null needs a flag: it is wider, and so is the `T?` of generic
 * code, which holds the value beside its flag whatever `T` is.
 */
bool sameTupleSlots(const IrType& held, const IrType& read);

/** The SIMD vector [name] names (`Float4`), or none. */
IrType vectorNamed(const std::string& name);
/** The SIMD vector of [lanes] lanes of [element], or none when std.simd has no such shape. */
IrType vectorOf(const IrType& element, int32_t lanes);
/**
 * The mask a lane-wise comparison of [vector] answers: as many lanes, each a
 * signed integer as wide as [vector]'s lane (`Float4` -> `Int4`).
 */
IrType maskOf(const IrType& vector);
/** Every SIMD vector shape, in declaration order. */
const std::vector<IrType>& vectors();
/** Bytes one lane of [vector] takes. */
int32_t laneBytes(const IrType& vector);

/** The width an integer / real literal is read at where nothing says which. */
IrType defaultInt();
IrType defaultFloat();

/** Whether a value declared [ref] is a borrow somebody else owns: `T&`, a failable `T& ?! E`, or one that may be missing. */
const TypeRefReference* borrowOf(const TypeRef& ref);
inline bool borrowed(const TypeRef& ref) { return borrowOf(ref) != nullptr; }
/** The IrType a type reference resolves to, [typeParams] erased. */
IrType resolve(Arena& arena, const TypeRef& ref, const OrderedSet<std::string>& typeParams = {});
}  // namespace IrTypes

/** The type's debug text. */
std::string toString(const IrType& type);
/** The type as a diagnostic names it, type arguments included. */
std::string shown(const IrType& type);
/** Structural equality of IrTypes. */
bool irEquals(const IrType& a, const IrType& b);
/** Also compares erased generic arguments and the storage behind a pointer. */
bool irSameStorage(const IrType& a, const IrType& b);
/** A string equal exactly when irEquals is: for sets and map keys. */
std::string irKey(const IrType& type);
/** True for a callable that owns an environment. */
bool isClosure(const IrType& type);
/** What parameter [index] of [type] takes, its receivers counted after the ordinary ones; none past them. */
IrType parameterOf(const IrTypeFunction& type, int32_t index);
/**
 * Whether a call through [type] lends its argument [index]'s own place, which the closure's writes reach: what a `T!`
 * parameter is, as `IrFunction::placeParams` are a named function's. The type is all either side knows of the other,
 * so it alone decides, for a pack too: how a backend passes the place is that backend's own convention.
 */
bool lendsPlace(const IrTypeFunction& type, int32_t index);

}  // namespace azora
