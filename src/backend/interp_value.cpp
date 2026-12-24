// See interp_value.h.
#include "backend/interp_value.h"

#include "base/numbers.h"
#include "base/text.h"
#include "ir/ir_optimizer.h"

#include <cmath>
#include <cstring>
#include <limits>
#include <thread>

namespace azora::interp {

// -- Construction ------------------------------------------------------------------------

Value nullValue() { return Value{}; }
Value unitValue() { return Value{UnitValue{}}; }
Value longValue(int64_t value) { return Value{value}; }
Value doubleValue(double value) { return Value{value}; }
Value floatValue(float value) { return Value{value}; }
Value boolValue(bool value) { return Value{value}; }
Value charValue(int32_t code) { return Value{CharValue{code}}; }
Value stringValue(std::string text) { return Value{std::make_shared<const std::string>(std::move(text))}; }
Value wideValue(WideInt value) { return Value{std::make_shared<const WideInt>(std::move(value))}; }
Value listValue(std::shared_ptr<ValueList> list) { return Value{std::move(list)}; }
Value listValue(std::vector<Value> items) {
    auto list = std::make_shared<ValueList>();
    list->items = std::move(items);
    return Value{std::move(list)};
}
Value mapValue(std::shared_ptr<ValueMap> map) { return Value{std::move(map)}; }
Value closureValue(std::shared_ptr<Closure> closure) { return Value{std::move(closure)}; }
Value taskValue(std::shared_ptr<TaskHandle> task) { return Value{std::move(task)}; }
Value pointerValue(std::shared_ptr<Pointer> pointer) { return Value{std::move(pointer)}; }
Value refCellValue(std::shared_ptr<RefCell> cell) { return Value{std::move(cell)}; }
Value reactiveValue(std::shared_ptr<ReactiveBinding> binding) { return Value{std::move(binding)}; }
Value lazyValue(std::shared_ptr<LazyBinding> binding) { return Value{std::move(binding)}; }
Value vectorValue(const IrType& type, std::vector<Value> lanes) {
    return Value{std::shared_ptr<const ValueVector>(std::make_shared<const ValueVector>(ValueVector{type, std::move(lanes)}))};
}

// -- Failures ----------------------------------------------------------------------------

const char* throwableName(Throwable kind) {
    switch (kind) {
        case Throwable::Thrown: return "Thrown";
        case Throwable::Panic: return "Panic";
        case Throwable::IllegalState: return "IllegalState";
        case Throwable::IllegalArgument: return "IllegalArgument";
        case Throwable::ClassCast: return "ClassCast";
        case Throwable::NullPointer: return "NullPointer";
        case Throwable::IndexOutOfBounds: return "IndexOutOfBounds";
        case Throwable::NoSuchElement: return "NoSuchElement";
        case Throwable::Arithmetic: return "Arithmetic";
        case Throwable::ConcurrentModification: return "ConcurrentModification";
        case Throwable::NumberFormat: return "NumberFormat";
        case Throwable::Cancellation: return "Cancellation";
        case Throwable::StackOverflow: return "StackOverflow";
    }
    return "Runtime";
}

std::string InterpError::messageOrName() const { return message ? *message : describe(); }

std::string InterpError::describe() const {
    std::string text = throwableName(kind);
    if (message) text += ": " + *message;
    return text;
}

void raise(Throwable kind, std::string message) { throw InterpError{kind, std::move(message), {}}; }

void raiseState(std::string message) { raise(Throwable::IllegalState, std::move(message)); }

void raiseThrown(Value value) {
    InterpError error{Throwable::Thrown, std::nullopt, value};
    if (!value.isNull()) error.message = valueText(value);
    throw error;
}

void raisePanic(const std::string& message) { raise(Throwable::Panic, "panic: " + message); }

namespace {

/** What a value is, as a cast failure names it. */
const char* runtimeKind(const Value& value) {
    switch (value.kind()) {
        case ValueKind::Null: return "null";
        case ValueKind::Unit: return "Unit";
        case ValueKind::Long: return "an integer";
        case ValueKind::Double: return "a Double";
        case ValueKind::Float: return "a Float";
        case ValueKind::Bool: return "a Bool";
        case ValueKind::Char: return "a Char";
        case ValueKind::String: return "a String";
        case ValueKind::Wide: return "a wide integer";
        case ValueKind::List: return "a list";
        case ValueKind::Map: return "a map";
        case ValueKind::Closure: return "a function";
        case ValueKind::Task: return "a task";
        case ValueKind::Pointer: return "a pointer";
        case ValueKind::RefCell: return "a reference cell";
        case ValueKind::Reactive: return "a reactive binding";
        case ValueKind::Lazy: return "a lazy binding";
        case ValueKind::Vector: return "a vector";
    }
    return "a value";
}

/** The kind a read asked for, as a cast failure names it. */
const char* expectedKind(Expected expected) {
    switch (expected) {
        case Expected::Long: return "an integer";
        case Expected::Double: return "a Double";
        case Expected::Bool: return "a Bool";
        case Expected::String: return "a String";
        case Expected::Char: return "a Char";
        case Expected::Number: return "a number";
        case Expected::List:
        case Expected::ElementList: return "a list";
        case Expected::Map: return "a map";
        case Expected::Pointer: return "a pointer";
    }
    return "a value";
}

}  // namespace

void raiseCast(const Value& value, Expected expected) {
    std::string target = expectedKind(expected);
    if (value.isNull()) raise(Throwable::NullPointer, "null where " + target + " is required");
    raise(Throwable::ClassCast, std::string(runtimeKind(value)) + " cannot be cast to " + target);
}

int64_t expectLong(const Value& value) {
    if (value.kind() != ValueKind::Long) raiseCast(value, Expected::Long);
    return value.asLong();
}

double expectDouble(const Value& value) {
    if (value.kind() != ValueKind::Double) raiseCast(value, Expected::Double);
    return value.asDouble();
}

bool expectBool(const Value& value) {
    if (value.kind() != ValueKind::Bool) raiseCast(value, Expected::Bool);
    return value.asBool();
}

const std::string& expectString(const Value& value) {
    if (value.kind() != ValueKind::String) raiseCast(value, Expected::String);
    return value.asString();
}

int32_t expectChar(const Value& value) {
    if (value.kind() != ValueKind::Char) raiseCast(value, Expected::Char);
    return value.asChar();
}

const std::shared_ptr<ValueList>& expectList(const Value& value) {
    if (value.kind() != ValueKind::List) raiseCast(value, Expected::List);
    return value.asList();
}

const std::shared_ptr<ValueMap>& expectMap(const Value& value) {
    if (value.kind() != ValueKind::Map) raiseCast(value, Expected::Map);
    return value.asMap();
}

const std::shared_ptr<Pointer>& expectPointer(const Value& value) {
    if (value.kind() != ValueKind::Pointer) raiseCast(value, Expected::Pointer);
    return value.asPointer();
}

// -- Lists -------------------------------------------------------------------------------

namespace {

[[noreturn]] void indexFailure(int64_t index, int32_t length) {
    raise(Throwable::IndexOutOfBounds, "Index " + str((long long)index) + " out of bounds for length " + str(length));
}

}  // namespace

void ValueList::add(Value value) {
    modCount++;
    items.push_back(std::move(value));
}

void ValueList::insert(int32_t index, Value value) {
    if (index < 0 || index > size()) {
        raise(Throwable::IndexOutOfBounds, "Index: " + str(index) + ", Size: " + str(size()));
    }
    modCount++;
    items.insert(items.begin() + index, std::move(value));
}

Value ValueList::removeAt(int32_t index) {
    if (index < 0 || index >= size()) indexFailure(index, size());
    modCount++;
    Value removed = std::move(items[(size_t)index]);
    items.erase(items.begin() + index);
    return removed;
}

bool ValueList::remove(const Value& value) {
    int32_t at = indexOf(value);
    if (at < 0) return false;
    modCount++;
    items.erase(items.begin() + at);
    return true;
}

void ValueList::clear() {
    modCount++;
    items.clear();
}

const Value& ValueList::get(int32_t index) const {
    if (index < 0 || index >= size()) indexFailure(index, size());
    return items[(size_t)index];
}

Value ValueList::set(int32_t index, Value value) {
    if (index < 0 || index >= size()) indexFailure(index, size());
    Value previous = std::move(items[(size_t)index]);
    items[(size_t)index] = std::move(value);
    return previous;
}

bool ValueList::contains(const Value& value) const { return indexOf(value) >= 0; }

int32_t ValueList::indexOf(const Value& value) const {
    for (size_t i = 0; i < items.size(); i++) {
        if (valueEquals(value, items[i])) return (int32_t)i;
    }
    return -1;
}

// -- Maps --------------------------------------------------------------------------------

namespace {

/** The size above which a map keeps a hash index rather than searching its entries. */
constexpr int32_t INDEXED = 12;

bool isStringKey(const Value& key, std::string_view name) {
    return key.kind() == ValueKind::String && key.asString() == name;
}

}  // namespace

int32_t ValueMap::indexOf(const Value& key) const {
    if (!index.empty()) {
        auto range = index.equal_range(valueHash(key));
        for (auto it = range.first; it != range.second; ++it) {
            if (valueEquals(key, entries[(size_t)it->second].first)) return it->second;
        }
        return -1;
    }
    for (size_t i = 0; i < entries.size(); i++) {
        if (valueEquals(key, entries[i].first)) return (int32_t)i;
    }
    return -1;
}

int32_t ValueMap::indexOfString(std::string_view name) const {
    if (!index.empty()) {
        auto range = index.equal_range(stringHash(name));
        for (auto it = range.first; it != range.second; ++it) {
            if (isStringKey(entries[(size_t)it->second].first, name)) return it->second;
        }
        return -1;
    }
    for (size_t i = 0; i < entries.size(); i++) {
        if (isStringKey(entries[i].first, name)) return (int32_t)i;
    }
    return -1;
}

void ValueMap::reindex() {
    index.clear();
    for (size_t i = 0; i < entries.size(); i++) index.emplace(valueHash(entries[i].first), (int32_t)i);
}

const Value* ValueMap::find(const Value& key) const {
    int32_t at = indexOf(key);
    return at < 0 ? nullptr : &entries[(size_t)at].second;
}

const Value* ValueMap::findString(std::string_view name) const {
    int32_t at = indexOfString(name);
    return at < 0 ? nullptr : &entries[(size_t)at].second;
}

Value* ValueMap::findString(std::string_view name) {
    int32_t at = indexOfString(name);
    return at < 0 ? nullptr : &entries[(size_t)at].second;
}

Value ValueMap::get(const Value& key) const {
    const Value* found = find(key);
    return found ? *found : Value{};
}

Value ValueMap::getString(std::string_view name) const {
    const Value* found = findString(name);
    return found ? *found : Value{};
}

void ValueMap::put(const Value& key, Value value) {
    int32_t at = indexOf(key);
    if (at >= 0) {
        entries[(size_t)at].second = std::move(value);
        return;
    }
    entries.emplace_back(key, std::move(value));
    if (!index.empty()) {
        index.emplace(valueHash(key), size() - 1);
    } else if (size() > INDEXED) {
        reindex();
    }
}

void ValueMap::putString(std::string_view name, Value value) {
    Value* found = findString(name);
    if (found) {
        *found = std::move(value);
        return;
    }
    put(stringValue(std::string(name)), std::move(value));
}

void ValueMap::clear() {
    entries.clear();
    index.clear();
}

std::optional<std::string> ValueMap::typeName() const {
    const Value* type = findString("__type");
    if (type && type->kind() == ValueKind::String) return type->asString();
    return std::nullopt;
}

// -- Scopes ------------------------------------------------------------------------------

void Place::waitUntilFree() const {
    // Another task has it for a moment only, unless it was interrupted there.
    for (int32_t i = 0; i < 200; i++) {
        if (!busy.load(std::memory_order_relaxed)) return;
    }
    std::this_thread::yield();
}

Scope::~Scope() {
    for (Variable* variable = first(); variable;) {
        Variable* following = variable->following();
        delete variable;
        variable = following;
    }
}

void Scope::add(std::string_view name, Value value) {
    auto* added = new Variable{name, {std::move(value)}};
    (last ? last->next : head).store(added, std::memory_order_release);
    last = added;
}

// -- Pointers and cells ------------------------------------------------------------------

Value Pointer::value() const {
    if (index < 0 || index >= buffer->size()) return Value{};
    return buffer->items[(size_t)index];
}

void Pointer::setValue(Value value) { buffer->set(index, std::move(value)); }

void addCell(std::vector<CellRef>& cells, const CellRef& cell) {
    for (const CellRef& existing : cells) {
        if (existing == cell) return;
    }
    cells.push_back(cell);
}

// -- Equality ----------------------------------------------------------------------------

namespace {

uint64_t canonicalDoubleBits(double value) {
    if (std::isnan(value)) return 0x7ff8000000000000ULL;
    return doubleBits(value);
}

uint32_t canonicalFloatBits(float value) {
    if (std::isnan(value)) return 0x7fc00000U;
    return floatBits(value);
}

bool mapEquals(const ValueMap& a, const ValueMap& b) {
    if (&a == &b) return true;
    if (a.size() != b.size()) return false;
    for (const auto& [key, value] : a.entries) {
        const Value* other = b.find(key);
        if (value.isNull()) {
            if (!other || !other->isNull()) return false;
        } else if (!other || !valueEquals(value, *other)) {
            return false;
        }
    }
    return true;
}

bool listEquals(const ValueList& a, const ValueList& b) {
    if (&a == &b) return true;
    if (a.items.size() != b.items.size()) return false;
    for (size_t i = 0; i < a.items.size(); i++) {
        if (!valueEquals(a.items[i], b.items[i])) return false;
    }
    return true;
}

template <class T>
bool sameObject(const Value& a, const Value& b) {
    return std::get<std::shared_ptr<T>>(a.v) == std::get<std::shared_ptr<T>>(b.v);
}

}  // namespace

bool valueEquals(const Value& a, const Value& b) {
    if (a.kind() != b.kind()) return false;
    switch (a.kind()) {
        case ValueKind::Null:
        case ValueKind::Unit: return true;
        case ValueKind::Long: return a.asLong() == b.asLong();
        case ValueKind::Double: return canonicalDoubleBits(a.asDouble()) == canonicalDoubleBits(b.asDouble());
        case ValueKind::Float: return canonicalFloatBits(a.asFloat()) == canonicalFloatBits(b.asFloat());
        case ValueKind::Bool: return a.asBool() == b.asBool();
        case ValueKind::Char: return a.asChar() == b.asChar();
        case ValueKind::String: return a.asString() == b.asString();
        case ValueKind::Wide: return a.asWide().equals(b.asWide());
        case ValueKind::List: return listEquals(*a.asList(), *b.asList());
        case ValueKind::Map: return mapEquals(*a.asMap(), *b.asMap());
        case ValueKind::Pointer:
            return a.asPointer()->buffer == b.asPointer()->buffer && a.asPointer()->index == b.asPointer()->index;
        case ValueKind::Closure: return sameObject<Closure>(a, b);
        case ValueKind::Task: return sameObject<TaskHandle>(a, b);
        case ValueKind::RefCell: return sameObject<RefCell>(a, b);
        case ValueKind::Reactive: return sameObject<ReactiveBinding>(a, b);
        case ValueKind::Lazy: return sameObject<LazyBinding>(a, b);
        case ValueKind::Vector: {
            const ValueVector& x = a.asVector();
            const ValueVector& y = b.asVector();
            if (x.lanes.size() != y.lanes.size()) return false;
            for (size_t i = 0; i < x.lanes.size(); i++) {
                if (!valueEquals(x.lanes[i], y.lanes[i])) return false;
            }
            return true;
        }
    }
    return false;
}

// -- Hashing -----------------------------------------------------------------------------

namespace {

/** The identity hash of an object: 31 bits, as the platform's are. */
int32_t identityHash(const void* object) {
    uint64_t x = (uint64_t)(uintptr_t)object;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    return (int32_t)(x & 0x7fffffff);
}

int32_t listHash(const ValueList& list) {
    uint32_t h = 1;
    for (const Value& item : list.items) h = 31 * h + (uint32_t)valueHash(item);
    return (int32_t)h;
}

int32_t longHash(int64_t value) { return (int32_t)(value ^ (int64_t)((uint64_t)value >> 32)); }

}  // namespace

int32_t valueHash(const Value& value) {
    switch (value.kind()) {
        case ValueKind::Null: return 0;
        case ValueKind::Unit: return identityHash(&value);
        case ValueKind::Long: return longHash(value.asLong());
        case ValueKind::Double: return longHash((int64_t)canonicalDoubleBits(value.asDouble()));
        case ValueKind::Float: return (int32_t)canonicalFloatBits(value.asFloat());
        case ValueKind::Bool: return value.asBool() ? 1231 : 1237;
        case ValueKind::Char: return value.asChar();
        case ValueKind::String: return stringHash(value.asString());
        case ValueKind::Wide: {
            const WideInt& wide = value.asWide();
            uint32_t h = 1;
            for (int32_t limb : wide.limbs) h = 31 * h + (uint32_t)limb;
            return (int32_t)(31u * (uint32_t)wide.bits + h);
        }
        case ValueKind::List: return listHash(*value.asList());
        case ValueKind::Map: {
            uint32_t h = 0;
            for (const auto& [key, item] : value.asMap()->entries) h += (uint32_t)(valueHash(key) ^ valueHash(item));
            return (int32_t)h;
        }
        case ValueKind::Pointer: {
            const Pointer& pointer = *value.asPointer();
            return (int32_t)((uint32_t)listHash(*pointer.buffer) * 31u + (uint32_t)pointer.index);
        }
        case ValueKind::Closure: return identityHash(value.asClosure().get());
        case ValueKind::Task: return identityHash(value.asTask().get());
        case ValueKind::RefCell: return identityHash(value.asRefCell().get());
        case ValueKind::Reactive: return identityHash(value.asReactive().get());
        case ValueKind::Lazy: return identityHash(value.asLazy().get());
        case ValueKind::Vector: {
            uint32_t h = 1;
            for (const Value& lane : value.asVector().lanes) h = 31 * h + (uint32_t)valueHash(lane);
            return (int32_t)h;
        }
    }
    return 0;
}

// -- Text --------------------------------------------------------------------------------

std::string doubleString(double value) { return doubleText(value); }

std::string floatString(float value) { return floatText(value); }


namespace {

std::string hex(int32_t value) {
    static const char digits[] = "0123456789abcdef";
    uint32_t v = (uint32_t)value;
    if (v == 0) return "0";
    std::string out;
    while (v != 0) {
        out.insert(out.begin(), digits[v & 15]);
        v >>= 4;
    }
    return out;
}

std::string objectText(const char* name, int32_t hash) { return std::string(name) + "@" + hex(hash); }

void appendText(std::string& out, const Value& value, const void* container, const char* self);

void appendList(std::string& out, const ValueList& list) {
    out += '[';
    bool first = true;
    for (const Value& item : list.items) {
        if (!first) out += ", ";
        first = false;
        appendText(out, item, &list, "(this Collection)");
    }
    out += ']';
}

void appendMap(std::string& out, const ValueMap& map) {
    out += '{';
    bool first = true;
    for (const auto& [key, item] : map.entries) {
        if (!first) out += ", ";
        first = false;
        appendText(out, key, &map, "(this Map)");
        out += '=';
        appendText(out, item, &map, "(this Map)");
    }
    out += '}';
}

void appendText(std::string& out, const Value& value, const void* container, const char* self) {
    if (value.kind() == ValueKind::List && value.asList().get() == container) {
        out += self;
    } else if (value.kind() == ValueKind::Map && value.asMap().get() == container) {
        out += self;
    } else {
        out += valueText(value);
    }
}

}  // namespace

std::string valueText(const Value& value) {
    switch (value.kind()) {
        case ValueKind::Null: return "null";
        case ValueKind::Unit: return "Unit";
        case ValueKind::Long: return str((long long)value.asLong());
        case ValueKind::Double: return doubleText(value.asDouble());
        case ValueKind::Float: return floatText(value.asFloat());
        case ValueKind::Bool: return value.asBool() ? "true" : "false";
        case ValueKind::Char: return codePointText(value.asChar());
        case ValueKind::String: return value.asString();
        case ValueKind::Wide: return value.asWide().toString();
        case ValueKind::List: {
            std::string out;
            appendList(out, *value.asList());
            return out;
        }
        case ValueKind::Map: {
            std::string out;
            appendMap(out, *value.asMap());
            return out;
        }
        case ValueKind::Closure:
            return objectText("Function", valueHash(value));
        case ValueKind::Task:
            return objectText("Task", valueHash(value));
        case ValueKind::Pointer:
            return objectText("Pointer", valueHash(value));
        case ValueKind::RefCell:
            return objectText("RefCell", valueHash(value));
        case ValueKind::Reactive:
            return objectText("ReactiveBinding", valueHash(value));
        case ValueKind::Lazy:
            return objectText("LazyBinding", valueHash(value));
        case ValueKind::Vector: {
            // "[1, 2, 3, 4]": a ULong lane is held as its bit pattern and written unsigned.
            const ValueVector& vector = value.asVector();
            const IrTypeInteger* integer = irAs<IrTypeInteger>(irCast<IrTypeVector>(vector.type).element);
            bool unsigned64 = integer && !integer->isSigned && integer->bits == 64;
            std::string out = "[";
            for (size_t i = 0; i < vector.lanes.size(); i++) {
                if (i > 0) out += ", ";
                out += unsigned64 ? str((unsigned long long)vector.lanes[i].asLong()) : valueText(vector.lanes[i]);
            }
            return out + "]";
        }
    }
    return "";
}

// -- Numbers -----------------------------------------------------------------------------

int64_t doubleToLong(double value) {
    if (std::isnan(value)) return 0;
    if (value >= 9223372036854775807.0) return std::numeric_limits<int64_t>::max();
    if (value <= -9223372036854775808.0) return std::numeric_limits<int64_t>::min();
    return (int64_t)value;
}

int32_t doubleToInt(double value) {
    if (std::isnan(value)) return 0;
    if (value >= 2147483647.0) return std::numeric_limits<int32_t>::max();
    if (value <= -2147483648.0) return std::numeric_limits<int32_t>::min();
    return (int32_t)value;
}

int64_t realToInteger(double value, const IrType& type) {
    const IrTypeInteger* integer = irAs<IrTypeInteger>(type);
    int32_t bits = integer ? integer->bits : 64;
    bool isSigned = integer ? integer->isSigned : !irIs<IrTypeUSize>(type);
    if (std::isnan(value)) return 0;
    double truncated = std::trunc(value);
    if (isSigned) {
        double limit = std::ldexp(1.0, bits - 1);
        int64_t most = (int64_t)(((uint64_t)1 << (bits - 1)) - 1);
        if (truncated <= -limit) return -most - 1;
        if (truncated >= limit) return most;
        return (int64_t)truncated;
    }
    if (truncated <= 0) return 0;
    if (truncated >= std::ldexp(1.0, bits)) return wrapInteger(type, (int64_t)std::numeric_limits<uint64_t>::max());
    return (int64_t)(uint64_t)truncated;
}

// -- Code points -------------------------------------------------------------------------

std::string codePointText(int32_t code) {
    std::u16string units;
    if (code < 0x10000) {
        units += (char16_t)((uint32_t)code & 0xFFFF);
    } else {
        uint32_t v = (uint32_t)code - 0x10000;
        units += (char16_t)((0xD800 + (v >> 10)) & 0xFFFF);
        units += (char16_t)((0xDC00 + (v & 0x3FF)) & 0xFFFF);
    }
    return encodeUtf8(units);
}

std::vector<int32_t> codePoints(std::string_view text) {
    std::u16string units = decodeWtf8(text);
    std::vector<int32_t> out;
    out.reserve(units.size());
    size_t i = 0;
    while (i < units.size()) {
        char16_t c = units[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < units.size() && units[i + 1] >= 0xDC00 && units[i + 1] <= 0xDFFF) {
            out.push_back(0x10000 + ((c - 0xD800) << 10) + (units[i + 1] - 0xDC00));
            i += 2;
        } else {
            out.push_back(c);
            i += 1;
        }
    }
    return out;
}

int32_t codePointCount(std::string_view text) {
    // Every lead byte starts one code point: a 4-byte sequence is a pair, a
    // 3-byte surrogate form a lone unit, and either counts once.
    int32_t n = 0;
    for (unsigned char c : text) {
        if ((c & 0xC0) != 0x80) n++;
    }
    return n;
}

size_t codePointOffset(std::string_view text, int32_t index) {
    size_t i = 0;
    int32_t n = 0;
    while (n < index && i < text.size()) {
        i++;
        while (i < text.size() && ((unsigned char)text[i] & 0xC0) == 0x80) i++;
        n++;
    }
    return i;
}

std::string concatText(std::string_view a, std::string_view b) {
    // A lone high surrogate is ED A0..AF xx; a lone low one ED B0..BF xx.
    if (a.size() >= 3 && b.size() >= 3 && (unsigned char)a[a.size() - 3] == 0xED &&
        ((unsigned char)a[a.size() - 2] & 0xF0) == 0xA0 && (unsigned char)b[0] == 0xED &&
        ((unsigned char)b[1] & 0xF0) == 0xB0) {
        std::string joined(a);
        joined += b;
        return encodeUtf8(decodeWtf8(joined));
    }
    std::string joined;
    joined.reserve(a.size() + b.size());
    joined += a;
    joined += b;
    return joined;
}

int compareByCodePoint(std::string_view a, std::string_view b) {
    std::vector<int32_t> x = codePoints(a);
    std::vector<int32_t> y = codePoints(b);
    size_t n = x.size() < y.size() ? x.size() : y.size();
    for (size_t i = 0; i < n; i++) {
        if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
    }
    return x.size() < y.size() ? -1 : (x.size() > y.size() ? 1 : 0);
}

}  // namespace azora::interp
