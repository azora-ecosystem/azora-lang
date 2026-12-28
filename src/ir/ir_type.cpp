// The IR's resolved types (see ir_type.h).
#include "ir/ir_type.h"

#include "base/failure.h"
#include "base/text.h"
#include "frontend/ast_util.h"

#include <functional>

namespace azora {

namespace IrTypes {

namespace {

template <class T>
IrType singleton() {
    static T instance;
    return &instance;
}

IrType width(int32_t bits, bool isSigned) {
    // One process-wide node per named width.
    static IrTypeInteger widths[] = {{8, true}, {8, false}, {16, true}, {16, false}, {32, true},
                                     {32, false}, {64, true}, {64, false}, {128, true}, {128, false}};
    for (IrTypeInteger& w : widths) {
        if (w.bits == bits && w.isSigned == isSigned) return &w;
    }
    AZORA_UNREACHABLE();
}

}  // namespace

IrType string() { return singleton<IrTypeString>(); }
IrType boolean() { return singleton<IrTypeBool>(); }
IrType unit() { return singleton<IrTypeUnit>(); }
IrType nothing() { return singleton<IrTypeNothing>(); }
IrType charType() { return singleton<IrTypeChar>(); }
IrType isize() { return singleton<IrTypeISize>(); }
IrType usize() { return singleton<IrTypeUSize>(); }
IrType doubleType() { return singleton<IrTypeDouble>(); }
IrType half() { return singleton<IrTypeHalf>(); }
IrType floatType() { return singleton<IrTypeFloat>(); }
IrType quad() { return singleton<IrTypeQuad>(); }
IrType any() { return singleton<IrTypeAny>(); }

IrType intType() { return width(32, true); }
IrType uintType() { return width(32, false); }
IrType byteType() { return width(8, true); }
IrType ubyteType() { return width(8, false); }
IrType shortType() { return width(16, true); }
IrType ushortType() { return width(16, false); }
IrType longType() { return width(64, true); }
IrType ulongType() { return width(64, false); }
IrType cent() { return width(128, true); }
IrType ucent() { return width(128, false); }

namespace {

/** One node per vector shape: 128- and 256-bit vectors of every integer width, Float and Double. */
std::vector<IrTypeVector>& vectorNodes() {
    static std::vector<IrTypeVector>* nodes = [] {
        auto* all = new std::vector<IrTypeVector>();
        all->reserve(20);
        struct Shape {
            const char* name;
            IrType element;
            int32_t lanes;
        };
        const Shape shapes[] = {
            {"Byte16", byteType(), 16},  {"UByte16", ubyteType(), 16},  {"Short8", shortType(), 8},  {"UShort8", ushortType(), 8},
            {"Int4", intType(), 4},      {"UInt4", uintType(), 4},      {"Long2", longType(), 2},    {"ULong2", ulongType(), 2},
            {"Float4", floatType(), 4},  {"Double2", doubleType(), 2},  {"Byte32", byteType(), 32},  {"UByte32", ubyteType(), 32},
            {"Short16", shortType(), 16}, {"UShort16", ushortType(), 16}, {"Int8", intType(), 8},    {"UInt8", uintType(), 8},
            {"Long4", longType(), 4},    {"ULong4", ulongType(), 4},    {"Float8", floatType(), 8},  {"Double4", doubleType(), 4},
        };
        for (const Shape& shape : shapes) all->push_back(IrTypeVector{shape.name, shape.element, shape.lanes});
        return all;
    }();
    return *nodes;
}

}  // namespace

IrType vectorNamed(const std::string& name) {
    for (IrTypeVector& node : vectorNodes()) {
        if (name == node.name) return &node;
    }
    return IrType{};
}

IrType vectorOf(const IrType& element, int32_t lanes) {
    for (IrTypeVector& node : vectorNodes()) {
        if (node.lanes == lanes && irEquals(node.element, element)) return &node;
    }
    return IrType{};
}

IrType maskOf(const IrType& vector) {
    const IrTypeVector& v = irCast<IrTypeVector>(vector);
    return vectorOf(width(laneBytes(vector) * 8, true), v.lanes);
}

const std::vector<IrType>& vectors() {
    static std::vector<IrType>* all = [] {
        auto* out = new std::vector<IrType>();
        for (IrTypeVector& node : vectorNodes()) out->push_back(&node);
        return out;
    }();
    return *all;
}

int32_t laneBytes(const IrType& vector) {
    const IrType& element = irCast<IrTypeVector>(vector).element;
    if (const IrTypeInteger* integer = irAs<IrTypeInteger>(element)) return integer->bits / 8;
    return irIs<IrTypeDouble>(element) ? 8 : 4;
}

IrType integer(Arena& arena, int32_t bits, bool isSigned) {
    if (namedWidth(bits, isSigned)) return width(bits, isSigned);
    return make(arena, IrTypeInteger{bits, isSigned});
}

const char* namedWidth(int32_t bits, bool isSigned) {
    switch (bits) {
        case 8: return isSigned ? "Byte" : "UByte";
        case 16: return isSigned ? "Short" : "UShort";
        case 32: return isSigned ? "Int" : "UInt";
        case 64: return isSigned ? "Long" : "ULong";
        case 128: return isSigned ? "Cent" : "UCent";
        default: return nullptr;
    }
}

OrderedMap<std::string, TypeRef>& aliases() {
    static OrderedMap<std::string, TypeRef>* map = new OrderedMap<std::string, TypeRef>();
    return *map;
}

IrType fromName(const std::string& name) {
    // The compiler's own primitives first.
    if (name == "__int") return intType();
    if (name == "__uint") return uintType();
    if (name == "__float") return floatType();
    if (name == "Int") return intType();
    if (name == "UInt") return uintType();
    if (name == "Double") return doubleType();
    if (name == "String") return string();
    if (name == "Bool") return boolean();
    if (name == "Unit") return unit();
    if (name == "Nothing") return nothing();
    if (name == "Char") return charType();
    if (name == "Byte") return byteType();
    if (name == "UByte") return ubyteType();
    if (name == "Short") return shortType();
    if (name == "UShort") return ushortType();
    if (name == "Long") return longType();
    if (name == "ULong") return ulongType();
    if (name == "ISize") return isize();
    if (name == "USize") return usize();
    if (name == "Cent") return cent();
    if (name == "UCent") return ucent();
    if (name == "Half") return half();
    if (name == "Float") return floatType();
    if (name == "Quad") return quad();
    if (name == "Any") return any();
    if (IrType vector = vectorNamed(name)) return vector;
    fail("Unknown type: " + name);
}

bool isPrimitiveName(const std::string& name) {
    try {
        fromName(name);
        return true;
    } catch (const CompileFailure&) {
        return false;
    }
}

bool isInteger(const IrType& type) { return irIs<IrTypeInteger>(type) || irIs<IrTypeISize>(type) || irIs<IrTypeUSize>(type); }
bool isFloat(const IrType& type) {
    return irIs<IrTypeHalf>(type) || irIs<IrTypeFloat>(type) || irIs<IrTypeDouble>(type) || irIs<IrTypeQuad>(type);
}
bool isNumeric(const IrType& type) { return isInteger(type) || isFloat(type); }

IrType optionalInner(const IrTypeNullable& type) {
    IrType inner = type.inner;
    while (const IrTypeNullable* nested = irAs<IrTypeNullable>(inner)) inner = nested->inner;
    return inner;
}

bool hasNullNiche(const IrType& type) {
    switch (type.kind()) {
        case IrTypeKind::String:
        case IrTypeKind::Array:
        case IrTypeKind::Map:
        case IrTypeKind::Set:
        case IrTypeKind::Tuple:
        case IrTypeKind::Function:
        case IrTypeKind::Task:
        case IrTypeKind::Variant:
        case IrTypeKind::Pointer:
        case IrTypeKind::Named:
            return true;
        default:
            return false;
    }
}

bool optionalInCell(const IrType& type) {
    const IrTypeNullable* optional = irAs<IrTypeNullable>(type);
    if (!optional) return false;
    IrType inner = optionalInner(*optional);
    return !hasNullNiche(inner) && !irIs<IrTypeAny>(inner);
}

bool crossesInCell(const IrType& type) {
    const IrTypeInteger* integer = irAs<IrTypeInteger>(type);
    return (integer && integer->bits > 64) || irIs<IrTypeQuad>(type) || irIs<IrTypeVector>(type) || optionalInCell(type);
}

bool sameTupleSlots(const IrType& held, const IrType& read) {
    if (const IrTypeNullable* optional = irAs<IrTypeNullable>(held)) return sameTupleSlots(optional->inner, read);
    if (const IrTypeNullable* optional = irAs<IrTypeNullable>(read)) return sameTupleSlots(held, optional->inner);
    const IrTypeArray* heldArray = irAs<IrTypeArray>(held);
    const IrTypeArray* readArray = irAs<IrTypeArray>(read);
    if (heldArray && readArray) return sameTupleSlots(heldArray->element, readArray->element);
    const IrTypeTuple* heldTuple = irAs<IrTypeTuple>(held);
    const IrTypeTuple* readTuple = irAs<IrTypeTuple>(read);
    if (!heldTuple || !readTuple || heldTuple->elements.size() != readTuple->elements.size()) return true;
    auto flagged = [](const IrType& part) {
        const IrTypeNullable* optional = irAs<IrTypeNullable>(part);
        return optional && (irIs<IrTypeAny>(optionalInner(*optional)) || optionalInCell(part));
    };
    for (size_t i = 0; i < heldTuple->elements.size(); i++) {
        const IrType& a = heldTuple->elements[i];
        const IrType& b = readTuple->elements[i];
        if (flagged(a) != flagged(b) || !sameTupleSlots(a, b)) return false;
    }
    return true;
}

IrType defaultInt() { return fromName(Literals::DEFAULT_INT); }
IrType defaultFloat() { return fromName(Literals::DEFAULT_FLOAT); }

const TypeRefReference* borrowOf(const TypeRef& ref) {
    if (const TypeRefFailable* failable = as<TypeRefFailable>(ref)) return borrowOf(failable->ok);
    if (const TypeRefNullable* optional = as<TypeRefNullable>(ref)) return borrowOf(optional->inner);
    return as<TypeRefReference>(ref);
}

IrType resolve(Arena& arena, const TypeRef& ref, const OrderedSet<std::string>& typeParams) {
    auto each = [&](const std::vector<TypeRef>& refs) {
        std::vector<IrType> out;
        out.reserve(refs.size());
        for (const TypeRef& r : refs) out.push_back(resolve(arena, r, typeParams));
        return out;
    };
    auto arrayOf = [&](const TypeRef& element, std::optional<int64_t> size) -> IrType {
        IrTypeArray array{resolve(arena, element, typeParams), size};
        if (const TypeRefReference* lent = borrowOf(element)) array.lent = lent->kind;
        return make(arena, std::move(array));
    };
    auto tupleOf = [&](const std::vector<TypeRef>& parts) -> IrType {
        IrTypeTuple out{each(parts), {}};
        for (size_t i = 0; i < parts.size(); i++) {
            if (const TypeRefReference* ref = borrowOf(parts[i])) out.lent.set((int32_t)i, ref->kind);
        }
        return make(arena, std::move(out));
    };
    switch (ref.kind()) {
        case TypeRefKind::Named: {
            const TypeRefNamed& named = cast<TypeRefNamed>(ref);
            if (TypeFunctionCall::isCall(named)) return any();
            if (typeParams.contains(named.name)) return any();
            // Skip self-referential aliases (`typealias Array<T> = Array<T, *>`).
            if (const TypeRef* alias = aliases().get(named.name)) {
                TypeRefNamed* target = as<TypeRefNamed>(*alias);
                if (!target || target->name != named.name) return resolve(arena, *alias, typeParams);
            }
            // `Int<7>` / `UInt<10000>` - a width stated as a number.
            if ((named.name == "Int" || named.name == "UInt") && named.args.size() == 1) {
                TypeRefConst* c = as<TypeRefConst>(named.args[0]);
                int32_t bits = c ? (int32_t)c->value : 0;
                if (!c || bits <= 0) return integer(arena, 32, named.name == "Int");
                return integer(arena, bits, named.name == "Int");
            }
            if (named.name == "Array") {
                if (named.args.size() == 2 && is<TypeRefConst>(named.args[1])) {
                    return arrayOf(named.args[0], cast<TypeRefConst>(named.args[1]).value);
                }
                TypeRefNamed* second = named.args.size() == 2 ? as<TypeRefNamed>(named.args[1]) : nullptr;
                if (second && (second->name == "*" || typeParams.contains(second->name))) {
                    return arrayOf(named.args[0], std::nullopt);
                }
                if (named.args.size() != 1) {
                    fail("Array expects one type argument (Array<T>) or a const size (Array<T, N>), got " +
                         str((int64_t)named.args.size()));
                }
                return arrayOf(named.args[0], std::nullopt);
            }
            if (named.name == "Var" && named.args.size() >= 2) return make(arena, IrTypeVariant{each(named.args)});
            // `Tuple<A, B>` is `(A, B)`; a variadic `Tuple<...T>` names the whole family.
            if (named.name == "Tuple" && !named.args.empty()) {
                bool anyVariadic = false;
                for (const TypeRef& a : named.args) {
                    TypeRefNamed* n = as<TypeRefNamed>(a);
                    if (n && n->variadic) anyVariadic = true;
                }
                TypeRefNamed* only = named.args.size() == 1 ? as<TypeRefNamed>(named.args[0]) : nullptr;
                bool singleParam = only && typeParams.contains(only->name);
                if (!anyVariadic && !singleParam) {
                    if (named.args.size() < 2) {
                        std::vector<std::string> shownArgs;
                        for (const TypeRef& a : named.args) shownArgs.push_back(toString(a));
                        fail("a tuple has at least two elements, so 'Tuple<" + join(shownArgs, ", ") +
                             ">' is not a tuple type; write the element type itself");
                    }
                    return tupleOf(named.args);
                }
            }
            if (named.args.empty() && isPrimitiveName(named.name)) return fromName(named.name);
            // Keep type and const arguments: a const one chooses the layout.
            IrTypeNamed out;
            out.name = named.name;
            out.args = each(named.args);
            for (const TypeRef& a : named.args) {
                TypeRefConst* c = as<TypeRefConst>(a);
                out.constArgs.push_back(c ? std::optional<int64_t>(c->value) : std::nullopt);
            }
            return make(arena, std::move(out));
        }
        case TypeRefKind::Array:
            return arrayOf(cast<TypeRefArray>(ref).element, std::nullopt);
        case TypeRefKind::Map:
            return make(arena, IrTypeMap{resolve(arena, cast<TypeRefMap>(ref).key, typeParams),
                                         resolve(arena, cast<TypeRefMap>(ref).value, typeParams)});
        case TypeRefKind::Set: return make(arena, IrTypeSet{resolve(arena, cast<TypeRefSet>(ref).element, typeParams)});
        case TypeRefKind::Function: {
            const TypeRefFunction& f = cast<TypeRefFunction>(ref);
            IrTypeFunction out;
            out.params = each(f.params);
            out.ret = resolve(arena, f.ret, typeParams);
            out.receivers = each(f.receivers);
            out.kind = f.kind;
            out.isEscaping = f.isEscaping;
            out.isInline = f.isInline;
            out.isForeign = f.isForeign;
            auto lent = [&](const TypeRef& parameter, size_t index) {
                const TypeRefReference* reference = as<TypeRefReference>(parameter);
                if (!reference) return;
                if (reference->kind == RefKind::MUTABLE) out.exclusive.add((int32_t)index);
                if (reference->kind == RefKind::BORROWED) out.shared.add((int32_t)index);
            };
            for (size_t i = 0; i < f.params.size(); i++) lent(f.params[i], i);
            for (size_t i = 0; i < f.receivers.size(); i++) lent(f.receivers[i], f.params.size() + i);
            return make(arena, std::move(out));
        }
        case TypeRefKind::Tuple: return tupleOf(cast<TypeRefTuple>(ref).elements);
        case TypeRefKind::Nullable: return make(arena, IrTypeNullable{resolve(arena, cast<TypeRefNullable>(ref).inner, typeParams)});
        case TypeRefKind::Pointer:
            return make(arena, IrTypePointer{resolve(arena, cast<TypeRefPointer>(ref).inner, typeParams), cast<TypeRefPointer>(ref).mutable_,
                                             cast<TypeRefPointer>(ref).stored ? resolve(arena, cast<TypeRefPointer>(ref).stored, typeParams) : IrType{}});
        // Checked references are erased after ownership analysis.
        case TypeRefKind::Reference: return resolve(arena, cast<TypeRefReference>(ref).inner, typeParams);
        // `T!ErrSet` is a T at runtime.
        case TypeRefKind::Failable: return resolve(arena, cast<TypeRefFailable>(ref).ok, typeParams);
        // A const-generic value standing alone is its Int value type.
        case TypeRefKind::Const: return intType();
        case TypeRefKind::None: break;
    }
    failArgument("Required value was null.");
}

}  // namespace IrTypes

namespace {

std::string joined(const std::vector<IrType>& types, const char* separator, const std::function<std::string(const IrType&)>& show) {
    std::string out;
    for (size_t i = 0; i < types.size(); i++) {
        if (i > 0) out += separator;
        out += show(types[i]);
    }
    return out;
}

std::string render(const IrType& type, const std::function<std::string(const IrType&)>& show, bool shownMode) {
    switch (type.kind()) {
        case IrTypeKind::None: return "null";
        case IrTypeKind::Integer: {
            const IrTypeInteger& i = irCast<IrTypeInteger>(type);
            if (const char* name = IrTypes::namedWidth(i.bits, i.isSigned)) return name;
            return std::string(i.isSigned ? "Int" : "UInt") + "<" + str(i.bits) + ">";
        }
        case IrTypeKind::String: return "String";
        case IrTypeKind::Bool: return "Bool";
        case IrTypeKind::Unit: return "Unit";
        case IrTypeKind::Nothing: return "Nothing";
        case IrTypeKind::Char: return "Char";
        case IrTypeKind::ISize: return "ISize";
        case IrTypeKind::USize: return "USize";
        case IrTypeKind::Double: return "Double";
        case IrTypeKind::Half: return "Half";
        case IrTypeKind::Float: return "Float";
        case IrTypeKind::Quad: return "Quad";
        case IrTypeKind::Any: return "Any";
        case IrTypeKind::Vector: return irCast<IrTypeVector>(type).name;
        case IrTypeKind::Array: {
            const IrTypeArray& a = irCast<IrTypeArray>(type);
            const IrTypeNullable* optional = a.lent ? irAs<IrTypeNullable>(a.element) : nullptr;
            std::string element = show(optional ? optional->inner : a.element);
            if (a.lent) element += *a.lent == RefKind::MUTABLE ? "!" : "&";
            if (optional) element += "?";
            if (a.size) return "Array<" + element + ", " + str(*a.size) + ">";
            return "Array<" + element + ">";
        }
        case IrTypeKind::Map: return "map[" + show(irCast<IrTypeMap>(type).key) + ", " + show(irCast<IrTypeMap>(type).value) + "]";
        case IrTypeKind::Set: return "set[" + show(irCast<IrTypeSet>(type).element) + "]";
        case IrTypeKind::Function: {
            const IrTypeFunction& f = irCast<IrTypeFunction>(type);
            auto shownFrom = [&](const std::vector<IrType>& types, size_t first) {
                std::string out;
                for (size_t i = 0; i < types.size(); i++) {
                    if (i > 0) out += ", ";
                    int32_t at = (int32_t)(first + i);
                    out += show(types[i]);
                    if (f.exclusive.contains(at)) out += "!";
                    else if (shownMode && f.shared.contains(at)) out += "&";
                }
                return out;
            };
            std::string context = shownFrom(f.receivers, f.params.size());
            if (f.receivers.size() > 1) context = "(" + context + ")";
            if (!f.receivers.empty()) context += ".";
            std::string arguments = "(" + shownFrom(f.params, 0) + ")";
            std::string prefix = std::string(f.isForeign ? "foreign " : "") +
                                 (f.kind == CallableKind::FUNC ? std::string() : std::string(surfaceName(f.kind)) + " ");
            return prefix + context + arguments + " -> " + show(f.ret);
        }
        case IrTypeKind::Task: return "Task<" + show(irCast<IrTypeTask>(type).result) + ">";
        case IrTypeKind::Tuple: {
            const IrTypeTuple& tuple = irCast<IrTypeTuple>(type);
            std::string out = "(";
            for (size_t i = 0; i < tuple.elements.size(); i++) {
                if (i) out += ", ";
                const RefKind* kind = tuple.lent.get((int32_t)i);
                const IrTypeNullable* optional = kind ? irAs<IrTypeNullable>(tuple.elements[i]) : nullptr;
                out += show(optional ? optional->inner : tuple.elements[i]);
                if (kind) out += *kind == RefKind::MUTABLE ? "!" : "&";
                if (optional) out += "?";
            }
            return out + ")";
        }
        case IrTypeKind::Variant: return "Var<" + joined(irCast<IrTypeVariant>(type).elements, ", ", show) + ">";
        case IrTypeKind::Nullable: return show(irCast<IrTypeNullable>(type).inner) + "?";
        case IrTypeKind::Pointer: {
            const IrTypePointer& p = irCast<IrTypePointer>(type);
            return show(p.inner) + (p.mutable_ ? "^" : "*");
        }
        case IrTypeKind::Named: {
            const IrTypeNamed& n = irCast<IrTypeNamed>(type);
            if (shownMode) {
                // `displayed()`: the arguments become part of the name.
                if (n.args.empty()) return n.name;
                std::string out = n.name + "<";
                for (size_t i = 0; i < n.args.size(); i++) {
                    if (i > 0) out += ", ";
                    if (i < n.constArgs.size() && n.constArgs[i]) out += str(*n.constArgs[i]);
                    else out += shown(n.args[i]);
                }
                return out + ">";
            }
            bool anyConst = false;
            for (const std::optional<int64_t>& c : n.constArgs) anyConst = anyConst || c.has_value();
            if (!anyConst) return n.name;
            std::string out = n.name + "<";
            for (size_t i = 0; i < n.constArgs.size(); i++) {
                if (i > 0) out += ", ";
                out += n.constArgs[i] ? str(*n.constArgs[i]) : std::string("_");
            }
            return out + ">";
        }
    }
    return "";
}

}  // namespace

std::string toString(const IrType& type) {
    return render(type, [](const IrType& t) { return toString(t); }, false);
}

std::string shown(const IrType& type) {
    return render(type, [](const IrType& t) { return shown(t); }, true);
}

template <bool storage>
static bool sameType(const IrType& a, const IrType& b) {
    if (a.kind() != b.kind()) return false;
    auto all = [](const std::vector<IrType>& x, const std::vector<IrType>& y) {
        if (x.size() != y.size()) return false;
        for (size_t i = 0; i < x.size(); i++) {
            if (!sameType<storage>(x[i], y[i])) return false;
        }
        return true;
    };
    switch (a.kind()) {
        case IrTypeKind::Integer:
            return irCast<IrTypeInteger>(a).bits == irCast<IrTypeInteger>(b).bits &&
                   irCast<IrTypeInteger>(a).isSigned == irCast<IrTypeInteger>(b).isSigned;
        case IrTypeKind::Vector:
            return irCast<IrTypeVector>(a).lanes == irCast<IrTypeVector>(b).lanes &&
                   sameType<storage>(irCast<IrTypeVector>(a).element, irCast<IrTypeVector>(b).element);
        case IrTypeKind::Array:
            return sameType<storage>(irCast<IrTypeArray>(a).element, irCast<IrTypeArray>(b).element) &&
                   irCast<IrTypeArray>(a).size == irCast<IrTypeArray>(b).size &&
                   irCast<IrTypeArray>(a).lent == irCast<IrTypeArray>(b).lent;
        case IrTypeKind::Map:
            return sameType<storage>(irCast<IrTypeMap>(a).key, irCast<IrTypeMap>(b).key) &&
                   sameType<storage>(irCast<IrTypeMap>(a).value, irCast<IrTypeMap>(b).value);
        case IrTypeKind::Set: return sameType<storage>(irCast<IrTypeSet>(a).element, irCast<IrTypeSet>(b).element);
        case IrTypeKind::Function: {
            const IrTypeFunction& x = irCast<IrTypeFunction>(a);
            const IrTypeFunction& y = irCast<IrTypeFunction>(b);
            return all(x.params, y.params) && sameType<storage>(x.ret, y.ret) && x.variadic == y.variadic && all(x.receivers, y.receivers) &&
                   x.kind == y.kind && x.isEscaping == y.isEscaping && x.isInline == y.isInline && x.isForeign == y.isForeign &&
                   x.exclusive.items == y.exclusive.items && x.shared.items == y.shared.items;
        }
        case IrTypeKind::Task: return sameType<storage>(irCast<IrTypeTask>(a).result, irCast<IrTypeTask>(b).result);
        case IrTypeKind::Tuple: {
            const IrTypeTuple& x = irCast<IrTypeTuple>(a);
            const IrTypeTuple& y = irCast<IrTypeTuple>(b);
            return x.lent == y.lent && all(x.elements, y.elements);
        }
        case IrTypeKind::Variant: return all(irCast<IrTypeVariant>(a).elements, irCast<IrTypeVariant>(b).elements);
        case IrTypeKind::Nullable: return sameType<storage>(irCast<IrTypeNullable>(a).inner, irCast<IrTypeNullable>(b).inner);
        case IrTypeKind::Pointer:
            return (!storage || sameType<storage>(irCast<IrTypePointer>(a).stored, irCast<IrTypePointer>(b).stored)) &&
                   sameType<storage>(irCast<IrTypePointer>(a).inner, irCast<IrTypePointer>(b).inner) &&
                   irCast<IrTypePointer>(a).mutable_ == irCast<IrTypePointer>(b).mutable_;
        // Nominal in its type arguments; the concrete const arguments are identity.
        case IrTypeKind::Named: {
            const IrTypeNamed& x = irCast<IrTypeNamed>(a);
            const IrTypeNamed& y = irCast<IrTypeNamed>(b);
            if (x.name != y.name) return false;
            if (storage && !all(x.args, y.args)) return false;
            std::vector<std::pair<size_t, int64_t>> xi;
            std::vector<std::pair<size_t, int64_t>> yi;
            for (size_t i = 0; i < x.constArgs.size(); i++) {
                if (x.constArgs[i]) xi.push_back({i, *x.constArgs[i]});
            }
            for (size_t i = 0; i < y.constArgs.size(); i++) {
                if (y.constArgs[i]) yi.push_back({i, *y.constArgs[i]});
            }
            return xi == yi;
        }
        default:
            return true;
    }
}

bool irEquals(const IrType& a, const IrType& b) { return sameType<false>(a, b); }
bool irSameStorage(const IrType& a, const IrType& b) { return sameType<true>(a, b); }

std::string irKey(const IrType& type) {
    auto list = [](const std::vector<IrType>& types) {
        std::string out = "[";
        for (const IrType& t : types) out += irKey(t) + ",";
        return out + "]";
    };
    switch (type.kind()) {
        case IrTypeKind::Integer: return "I" + str(irCast<IrTypeInteger>(type).bits) + (irCast<IrTypeInteger>(type).isSigned ? "s" : "u");
        case IrTypeKind::Array: {
            const IrTypeArray& a = irCast<IrTypeArray>(type);
            std::string mode = !a.lent ? "" : *a.lent == RefKind::MUTABLE ? "!" : "&";
            return "A(" + mode + irKey(a.element) + "," + (a.size ? str(*a.size) : std::string("-")) + ")";
        }
        case IrTypeKind::Map: return "M(" + irKey(irCast<IrTypeMap>(type).key) + "," + irKey(irCast<IrTypeMap>(type).value) + ")";
        case IrTypeKind::Set: return "S(" + irKey(irCast<IrTypeSet>(type).element) + ")";
        case IrTypeKind::Function: {
            const IrTypeFunction& f = irCast<IrTypeFunction>(type);
            std::string borrows;
            for (int32_t i : f.exclusive) borrows += "!" + str(i);
            for (int32_t i : f.shared) borrows += "&" + str(i);
            return "F(" + list(f.params) + irKey(f.ret) + (f.variadic ? "v" : "") + list(f.receivers) + str((int)f.kind) +
                   (f.isEscaping ? "e" : "") + (f.isInline ? "i" : "") + (f.isForeign ? "f" : "") + borrows + ")";
        }
        case IrTypeKind::Task: return "T(" + irKey(irCast<IrTypeTask>(type).result) + ")";
        case IrTypeKind::Tuple: {
            const IrTypeTuple& tuple = irCast<IrTypeTuple>(type);
            std::string key = "U" + list(tuple.elements);
            for (size_t i = 0; i < tuple.elements.size(); i++) {
                if (const RefKind* kind = tuple.lent.get((int32_t)i)) key += (*kind == RefKind::MUTABLE ? "!" : "&") + str((int32_t)i);
            }
            return key;
        }
        case IrTypeKind::Variant: return "V" + list(irCast<IrTypeVariant>(type).elements);
        case IrTypeKind::Nullable: return "Q(" + irKey(irCast<IrTypeNullable>(type).inner) + ")";
        case IrTypeKind::Pointer:
            return "P(" + irKey(irCast<IrTypePointer>(type).inner) + (irCast<IrTypePointer>(type).mutable_ ? "^" : "*") + ")";
        case IrTypeKind::Named: {
            const IrTypeNamed& n = irCast<IrTypeNamed>(type);
            std::string out = "N(" + n.name;
            for (size_t i = 0; i < n.constArgs.size(); i++) {
                if (n.constArgs[i]) out += "|" + str((int64_t)i) + ":" + str(*n.constArgs[i]);
            }
            return out + ")";
        }
        default: return toString(type);
    }
}

bool isClosure(const IrType& type) {
    IrTypeFunction* f = irAs<IrTypeFunction>(type);
    return f && !f->isForeign;
}

IrType parameterOf(const IrTypeFunction& type, int32_t index) {
    size_t at = (size_t)index;
    if (at < type.params.size()) return type.params[at];
    at -= type.params.size();
    return at < type.receivers.size() ? type.receivers[at] : IrType{};
}

bool lendsPlace(const IrTypeFunction& type, int32_t index) {
    if (type.isForeign || !type.exclusive.contains(index)) return false;
    IrType parameter = parameterOf(type, index);
    return parameter && !irIs<IrTypeUnit>(parameter) && !irIs<IrTypeNothing>(parameter) && !irIs<IrTypeTask>(parameter);
}

}  // namespace azora
