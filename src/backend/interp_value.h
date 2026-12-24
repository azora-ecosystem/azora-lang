// The values the IR interpreter computes with, and the rules they follow.
//
// A value is one of a fixed set of kinds: null, Unit, a 64-bit integer, a
// Double, a Float, a Bool, a Char (one code point), a String, a 128-bit
// integer, a list, a map, a closure, a task, a pointer into a list, and the
// three bindings a scope can hold in place of a plain value (a reference cell,
// a reactive binding and a lazy binding), and a SIMD vector of std.simd.
// Every integer type is held as a 64-bit integer; Cent and UCent are 128-bit
// values.
//
// Strings are UTF-8, a lone surrogate kept as its 3-byte form (base/text.h).
// Lists and maps are shared and mutable: copying a value copies the reference.
// A map keeps its keys in insertion order; a pack instance is a map from field
// names to values whose "__type" entry names its type.
//
// Equality, hashing and text follow the language runtime's rules: an integer
// equals only an integer, a Double only a Double (bit for bit, so NaN equals
// NaN and 0.0 differs from -0.0), lists element by element, maps entry by
// entry regardless of order, and closures, tasks and cells by identity.
#pragma once

#include "backend/wide_int.h"
#include "ir/ir.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace azora::interp {

struct ValueList;
struct ValueMap;
struct Closure;
struct TaskHandle;
struct Pointer;
struct RefCell;
struct ReactiveBinding;
struct LazyBinding;
struct ValueVector;

struct NullValue {};
struct UnitValue {};
/** A `Char` at run time: one Unicode code point. */
struct CharValue {
    int32_t code = 0;
};

using StringRef = std::shared_ptr<const std::string>;
using WideRef = std::shared_ptr<const WideInt>;

enum class ValueKind : uint8_t {
    Null,
    Unit,
    Long,
    Double,
    Float,
    Bool,
    Char,
    String,
    Wide,
    List,
    Map,
    Closure,
    Task,
    Pointer,
    RefCell,
    Reactive,
    Lazy,
    Vector,
};

struct Value {
    std::variant<NullValue, UnitValue, int64_t, double, float, bool, CharValue, StringRef, WideRef,
                 std::shared_ptr<ValueList>, std::shared_ptr<ValueMap>, std::shared_ptr<Closure>,
                 std::shared_ptr<TaskHandle>, std::shared_ptr<Pointer>, std::shared_ptr<RefCell>,
                 std::shared_ptr<ReactiveBinding>, std::shared_ptr<LazyBinding>, std::shared_ptr<const ValueVector>>
        v;

    ValueKind kind() const { return (ValueKind)v.index(); }
    bool isNull() const { return v.index() == 0; }
    /** Long, Double or Float: the kinds that are numbers. */
    bool isNumber() const { return kind() == ValueKind::Long || kind() == ValueKind::Double || kind() == ValueKind::Float; }

    int64_t asLong() const { return std::get<int64_t>(v); }
    double asDouble() const { return std::get<double>(v); }
    float asFloat() const { return std::get<float>(v); }
    bool asBool() const { return std::get<bool>(v); }
    int32_t asChar() const { return std::get<CharValue>(v).code; }
    const std::string& asString() const { return *std::get<StringRef>(v); }
    const WideInt& asWide() const { return *std::get<WideRef>(v); }
    const std::shared_ptr<ValueList>& asList() const { return std::get<std::shared_ptr<ValueList>>(v); }
    const std::shared_ptr<ValueMap>& asMap() const { return std::get<std::shared_ptr<ValueMap>>(v); }
    const std::shared_ptr<Closure>& asClosure() const { return std::get<std::shared_ptr<Closure>>(v); }
    const std::shared_ptr<TaskHandle>& asTask() const { return std::get<std::shared_ptr<TaskHandle>>(v); }
    const std::shared_ptr<Pointer>& asPointer() const { return std::get<std::shared_ptr<Pointer>>(v); }
    const std::shared_ptr<RefCell>& asRefCell() const { return std::get<std::shared_ptr<RefCell>>(v); }
    const std::shared_ptr<ReactiveBinding>& asReactive() const { return std::get<std::shared_ptr<ReactiveBinding>>(v); }
    const std::shared_ptr<LazyBinding>& asLazy() const { return std::get<std::shared_ptr<LazyBinding>>(v); }
    const ValueVector& asVector() const { return *std::get<std::shared_ptr<const ValueVector>>(v); }
};

Value nullValue();
Value unitValue();
Value longValue(int64_t value);
Value doubleValue(double value);
Value floatValue(float value);
Value boolValue(bool value);
Value charValue(int32_t code);
Value stringValue(std::string text);
Value wideValue(WideInt value);
Value listValue(std::shared_ptr<ValueList> list);
Value listValue(std::vector<Value> items);
Value mapValue(std::shared_ptr<ValueMap> map);
Value closureValue(std::shared_ptr<Closure> closure);
Value taskValue(std::shared_ptr<TaskHandle> task);
Value pointerValue(std::shared_ptr<Pointer> pointer);
Value refCellValue(std::shared_ptr<RefCell> cell);
Value reactiveValue(std::shared_ptr<ReactiveBinding> binding);
Value lazyValue(std::shared_ptr<LazyBinding> binding);
/** A vector of [type] (an IrTypeVector) holding [lanes]. */
Value vectorValue(const IrType& type, std::vector<Value> lanes);

/** A growable list; [modCount] counts structural changes, which an iteration in progress checks. */
struct ValueList {
    std::vector<Value> items;
    int64_t modCount = 0;
    /** For a tuple, the parts it owns, a bit for each (IrExprTupleLit::owned); an array owns every element. */
    std::optional<uint64_t> owned;

    int32_t size() const { return (int32_t)items.size(); }
    void add(Value value);
    void insert(int32_t index, Value value);
    Value removeAt(int32_t index);
    /** Removes the first element equal to [value]; whether there was one. */
    bool remove(const Value& value);
    void clear();
    /** The element at [index]; IndexOutOfBounds "Index i out of bounds for length n" outside. */
    const Value& get(int32_t index) const;
    /** Replaces the element at [index], answering the one it held. */
    Value set(int32_t index, Value value);
    bool contains(const Value& value) const;
    int32_t indexOf(const Value& value) const;
};

/** An insertion-ordered map with keys compared by value equality. Entries are only added, replaced or cleared. */
struct ValueMap {
    std::vector<std::pair<Value, Value>> entries;

    int32_t size() const { return (int32_t)entries.size(); }
    bool isEmpty() const { return entries.empty(); }
    /** The value under [key], or none when there is no such key. */
    const Value* find(const Value& key) const;
    /** The value under the string key [name], or none. */
    const Value* findString(std::string_view name) const;
    Value* findString(std::string_view name);
    bool containsKey(const Value& key) const { return find(key) != nullptr; }
    bool containsString(std::string_view name) const { return findString(name) != nullptr; }
    /** The value under [key], null when absent. */
    Value get(const Value& key) const;
    Value getString(std::string_view name) const;
    void put(const Value& key, Value value);
    void putString(std::string_view name, Value value);
    void clear();
    /** The text the "__type" entry holds, or none. */
    std::optional<std::string> typeName() const;

private:
    // Hash index over [entries], kept once the map is large enough to need one.
    std::unordered_multimap<int32_t, int32_t> index;
    int32_t indexOf(const Value& key) const;
    int32_t indexOfString(std::string_view name) const;
    void reindex();
};

/**
 * A std.simd vector: one value per lane - a Long wrapped to the lane's width
 * as every integer is, a Float or a Double. It never changes: writing a lane
 * makes another vector, so copies of a vector are independent as numbers are.
 */
struct ValueVector {
    IrType type;
    std::vector<Value> lanes;
};

/** One scope of variables: names in definition order. */
struct Scope {
    std::vector<std::pair<std::string, Value>> entries;

    Value* find(std::string_view name);
    const Value* find(std::string_view name) const;
    bool contains(std::string_view name) const { return find(name) != nullptr; }
    /** Sets [name], adding it at the end when it is new. */
    void set(std::string_view name, Value value);
    void remove(std::string_view name);
};
using ScopeRef = std::shared_ptr<Scope>;

/** What a closure's value captures own, shared by its clones; the last one released frees them. */
struct ClosureLifetime {
    ScopeRef captures;
    int32_t references = 1;
};

/** A lambda value with the scopes it was defined in. */
struct Closure {
    const std::vector<IrParam>* params = nullptr;
    const std::vector<IrStmt>* body = nullptr;
    std::vector<ScopeRef> capturedScopes;
    IrType returnType;
    /** The parameters that are the caller's own places (`T!`), by index; none where its type is not known. */
    const OrderedSet<int32_t>* places = nullptr;
    std::shared_ptr<ClosureLifetime> lifetime;
    bool released = false;
};

/** A heap pointer: a position in a shared buffer. */
struct Pointer {
    std::shared_ptr<ValueList> buffer;
    int32_t index = 0;

    /** The pointee; null when the position is past the buffer (a pointer to nothing). */
    Value value() const;
    void setValue(Value value);
};

/** A `ref`/`out` parameter's cell: reads and writes of the name go through it. */
struct RefCell {
    Value value;
};

struct RuntimeEffect;

/** The shared, versioned storage behind one reactive binding. */
struct ReactiveCell {
    Value value;
    int64_t version = 0;
    /** The effects subscribed to this cell, in subscription order. */
    std::vector<std::shared_ptr<RuntimeEffect>> effects;
};
using CellRef = std::shared_ptr<ReactiveCell>;

struct ReactiveBinding {
    CellRef cell;
};

/** A local initializer evaluated when first read, and again when a reactive cell it read has changed. */
struct LazyBinding {
    IrType type;
    IrExpr initializer;
    bool initialized = false;
    bool evaluating = false;
    Value value;
    /** Each cell the last evaluation read, with the version it read. */
    std::vector<std::pair<CellRef, int64_t>> dependencies;
};

struct RuntimeEffect {
    int32_t id = 0;
    const std::vector<IrStmt>* body = nullptr;
    bool automatic = false;
    const std::vector<std::string>* explicitDependencies = nullptr;
    /** `effect done == true { … }`; none for the dependency forms. */
    IrExpr condition;
    std::vector<CellRef> dependencies;
    bool running = false;
    bool conditionWasTrue = false;
};

/** Adds [cell] to [cells] unless it is there already (an ordered identity set). */
void addCell(std::vector<CellRef>& cells, const CellRef& cell);

// -- Failures ----------------------------------------------------------------------------

/** What went wrong while a program ran, as the runtime classifies it. */
enum class Throwable : uint8_t {
    Thrown,                  // `throw value` or `fail`, which `try`/`catch` catches
    Panic,                   // an unrecoverable runtime abort ("panic: …")
    IllegalState,            // a failed check or an unsupported operation
    IllegalArgument,         // a rejected argument
    ClassCast,               // a value of the wrong kind
    NullPointer,             // null where a value is required
    IndexOutOfBounds,        // a list index outside the list
    NoSuchElement,           // an empty list asked for an element
    Arithmetic,              // an integer division by zero
    ConcurrentModification,  // a list changed while being iterated
    NumberFormat,            // text that is not a number
    Cancellation,            // a cancelled task, or a task of a cancelled run
    StackOverflow,           // recursion deeper than the stack
};

struct InterpError {
    Throwable kind = Throwable::IllegalState;
    std::optional<std::string> message;
    /** The thrown value, for Thrown. */
    Value value;

    /** Whether the runtime counts it as an exception a runner reports (all but StackOverflow). */
    bool isException() const { return kind != Throwable::StackOverflow; }
    /** Its message, or its kind's name when it has none. */
    std::string messageOrName() const;
    /** Its kind's name, then `: message` when it has one. */
    std::string describe() const;
};

/** The name a failure of [kind] is reported by. */
const char* throwableName(Throwable kind);

[[noreturn]] void raise(Throwable kind, std::string message);
[[noreturn]] void raiseState(std::string message);
/** A thrown value: its message is the value's text, none for null. */
[[noreturn]] void raiseThrown(Value value);
[[noreturn]] void raisePanic(const std::string& message);
/** The kinds a value is read as, for the failure a wrong kind raises. */
enum class Expected : uint8_t { Long, Double, Bool, String, Char, Number, List, ElementList, Map, Pointer };
/** [value] read as [expected] failed: ClassCast, or NullPointer for null. */
[[noreturn]] void raiseCast(const Value& value, Expected expected);

/** [value] as the kind named, or the failure reading it as that kind raises. */
int64_t expectLong(const Value& value);
double expectDouble(const Value& value);
bool expectBool(const Value& value);
const std::string& expectString(const Value& value);
int32_t expectChar(const Value& value);
const std::shared_ptr<ValueList>& expectList(const Value& value);
const std::shared_ptr<ValueMap>& expectMap(const Value& value);
const std::shared_ptr<Pointer>& expectPointer(const Value& value);

// -- Equality, hashing, text -------------------------------------------------------------

bool valueEquals(const Value& a, const Value& b);
int32_t valueHash(const Value& value);
/** The value's text, as a string template renders it. */
std::string valueText(const Value& value);
/** A Double as text: `1.0`, `1.0E10`, `NaN`. */
std::string doubleString(double value);
std::string floatString(float value);

// -- Numeric conversions -------------------------------------------------------------------

/** A Double truncated to a 64-bit integer, saturating; NaN is 0. */
int64_t doubleToLong(double value);
/** A Double truncated to a 32-bit integer, saturating; NaN is 0. */
int32_t doubleToInt(double value);
/**
 * The real number [value] as an integer of [type] (`as` from a real number):
 * truncated toward zero and saturated to the type's range, NaN being 0; a
 * 64-bit unsigned result is held wrapped, as the interpreter holds every ULong.
 */
int64_t realToInteger(double value, const IrType& type);

/** The code point a CharValue holds, as text: one UTF-16 unit or a pair. */
std::string codePointText(int32_t code);
/** The code points of [text]; a lone surrogate is one of its own value. */
std::vector<int32_t> codePoints(std::string_view text);
/** How many code points [text] holds. */
int32_t codePointCount(std::string_view text);
/** The byte offset of code point [index] in [text]; the count gives its end. */
size_t codePointOffset(std::string_view text, int32_t index);
/** Joins two strings; a high surrogate ending [a] and a low one starting [b] become one pair. */
std::string concatText(std::string_view a, std::string_view b);
/** Compares by code point, as UTF-8 bytes compare. */
int compareByCodePoint(std::string_view a, std::string_view b);

}  // namespace azora::interp
