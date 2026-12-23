// See interp_vectors.h.
#include "backend/interp_vectors.h"

#include "base/text.h"
#include "ir/ir_optimizer.h"
#include "ir/mangling.h"

#include <bit>
#include <cmath>
#include <functional>
#include <limits>

namespace azora::interp {

namespace {

/** What a lane holds and how it computes. */
struct Lane {
    IrType type;
    enum Kind : uint8_t { Signed, Unsigned, Float, Double } kind = Signed;
    int32_t bits = 0;

    bool isReal() const { return kind == Float || kind == Double; }
};

Lane laneOf(const IrType& vector) {
    Lane lane;
    lane.type = irCast<IrTypeVector>(vector).element;
    if (const IrTypeInteger* integer = irAs<IrTypeInteger>(lane.type)) {
        lane.kind = integer->isSigned ? Lane::Signed : Lane::Unsigned;
        lane.bits = integer->bits;
    } else if (irIs<IrTypeFloat>(lane.type)) {
        lane.kind = Lane::Float;
        lane.bits = 32;
    } else {
        lane.kind = Lane::Double;
        lane.bits = 64;
    }
    return lane;
}

const ValueVector& expectVector(const Value& value) {
    if (value.kind() != ValueKind::Vector) raiseState("a vector was expected, got " + valueText(value));
    return value.asVector();
}

/** [value] as a lane of [lane]: an integer wrapped to its width, a real number in its precision. */
Value toLane(const Value& value, const Lane& lane) {
    switch (lane.kind) {
        case Lane::Signed:
        case Lane::Unsigned: return longValue(wrapInteger(lane.type, expectLong(value)));
        case Lane::Float:
            if (value.kind() == ValueKind::Float) return value;
            if (value.kind() == ValueKind::Double) return floatValue((float)value.asDouble());
            return floatValue((float)expectLong(value));
        case Lane::Double:
            if (value.kind() == ValueKind::Double) return value;
            if (value.kind() == ValueKind::Float) return doubleValue((double)value.asFloat());
            return doubleValue((double)expectLong(value));
    }
    return value;
}

/** [index] checked against a vector of [count] lanes. */
size_t laneIndex(const Value& index, size_t count) {
    int64_t at = expectLong(index);
    if (at < 0 || at >= (int64_t)count) {
        raise(Throwable::IndexOutOfBounds, "Index " + str((long long)at) + " out of bounds for length " + str((long long)count));
    }
    return (size_t)at;
}

/** Checks that [count] elements from [at] are inside an array of [length]; the failure names the first one that is not. */
void checkSpan(int64_t at, size_t count, size_t length) {
    if (at < 0 || at > (int64_t)length - (int64_t)count) {
        int64_t first = at < 0 ? at : (at > (int64_t)length ? at : (int64_t)length);
        raise(Throwable::IndexOutOfBounds, "Index " + str((long long)first) + " out of bounds for length " + str((long long)length));
    }
}

/** Whether lane [a] is less than lane [b], as the lane type orders them (a NaN is less than nothing). */
bool laneLess(const Value& a, const Value& b, const Lane& lane) {
    switch (lane.kind) {
        case Lane::Signed: return a.asLong() < b.asLong();
        case Lane::Unsigned: return (uint64_t)a.asLong() < (uint64_t)b.asLong();
        case Lane::Float: return a.asFloat() < b.asFloat();
        case Lane::Double: return a.asDouble() < b.asDouble();
    }
    return false;
}

/** Whether lanes [a] and [b] are equal: integers bit for bit, real numbers as IEEE 754 compares them. */
bool laneEqual(const Value& a, const Value& b, const Lane& lane) {
    switch (lane.kind) {
        case Lane::Signed:
        case Lane::Unsigned: return a.asLong() == b.asLong();
        case Lane::Float: return a.asFloat() == b.asFloat();
        case Lane::Double: return a.asDouble() == b.asDouble();
    }
    return false;
}

/** Whether a mask lane is set. */
bool isSet(const Value& lane) { return lane.asLong() != 0; }

/** `a op b` for one lane. */
Value laneBinary(IrBinaryOp op, const Value& a, const Value& b, const Lane& lane) {
    if (lane.kind == Lane::Float) {
        float x = a.asFloat();
        float y = b.asFloat();
        switch (op) {
            case IrBinaryOp::ADD: return floatValue(x + y);
            case IrBinaryOp::SUB: return floatValue(x - y);
            case IrBinaryOp::MUL: return floatValue(x * y);
            case IrBinaryOp::DIV: return floatValue(x / y);
            default: break;
        }
    } else if (lane.kind == Lane::Double) {
        double x = a.asDouble();
        double y = b.asDouble();
        switch (op) {
            case IrBinaryOp::ADD: return doubleValue(x + y);
            case IrBinaryOp::SUB: return doubleValue(x - y);
            case IrBinaryOp::MUL: return doubleValue(x * y);
            case IrBinaryOp::DIV: return doubleValue(x / y);
            default: break;
        }
    } else {
        uint64_t x = (uint64_t)a.asLong();
        uint64_t y = (uint64_t)b.asLong();
        auto wrapped = [&](uint64_t bits) { return longValue(wrapInteger(lane.type, (int64_t)bits)); };
        auto count = [&]() {
            // A count outside the lane's width panics, as it does for one integer.
            bool inside = lane.kind == Lane::Unsigned ? y < (uint64_t)lane.bits : (int64_t)y >= 0 && (int64_t)y < lane.bits;
            if (!inside) raiseState("panic: integer shift count is outside the operand width");
            return (int32_t)y;
        };
        switch (op) {
            case IrBinaryOp::ADD: return wrapped(x + y);
            case IrBinaryOp::SUB: return wrapped(x - y);
            case IrBinaryOp::MUL: return wrapped(x * y);
            case IrBinaryOp::BIT_AND: return wrapped(x & y);
            case IrBinaryOp::BIT_OR: return wrapped(x | y);
            case IrBinaryOp::BIT_XOR: return wrapped(x ^ y);
            case IrBinaryOp::SHL: return wrapped(x << count());
            case IrBinaryOp::SHR:
                // A signed lane is held sign-extended and an unsigned one zero-extended, so either shift is exact.
                if (lane.kind == Lane::Signed) return wrapped((uint64_t)(a.asLong() >> count()));
                return wrapped(x >> count());
            case IrBinaryOp::USHR: return wrapped((x & (~0ULL >> (64 - lane.bits))) >> count());
            default: break;
        }
    }
    raiseState("cannot apply this operator to the lanes of a vector");
}

/** One lane converted from [from] to [to]: integers wrap, real numbers round to nearest, real to integer saturates (NaN is 0). */
Value convertLane(const Value& value, const Lane& from, const Lane& to) {
    if (!from.isReal()) {
        int64_t integer = value.asLong();
        if (!to.isReal()) return longValue(wrapInteger(to.type, integer));
        if (from.kind == Lane::Unsigned) {
            return to.kind == Lane::Float ? floatValue((float)(uint64_t)integer) : doubleValue((double)(uint64_t)integer);
        }
        return to.kind == Lane::Float ? floatValue((float)integer) : doubleValue((double)integer);
    }
    double real = from.kind == Lane::Float ? (double)value.asFloat() : value.asDouble();
    if (to.kind == Lane::Float) return floatValue(from.kind == Lane::Float ? value.asFloat() : (float)real);
    if (to.kind == Lane::Double) return doubleValue(real);
    return longValue(realToInteger(real, to.type));
}

Value mapLanes(const Value& value, const std::function<Value(const Value&)>& f) {
    const ValueVector& v = expectVector(value);
    std::vector<Value> lanes;
    lanes.reserve(v.lanes.size());
    for (const Value& lane : v.lanes) lanes.push_back(f(lane));
    return vectorValue(v.type, std::move(lanes));
}

/** The mask of comparing every lane of [a] and [b] with [test]: every bit set where it holds. */
Value compareLanes(const Value& a, const Value& b, const IrType& mask, const std::function<bool(const Value&, const Value&, const Lane&)>& test) {
    const ValueVector& x = expectVector(a);
    const ValueVector& y = expectVector(b);
    Lane lane = laneOf(x.type);
    std::vector<Value> lanes;
    lanes.reserve(x.lanes.size());
    for (size_t i = 0; i < x.lanes.size(); i++) lanes.push_back(longValue(test(x.lanes[i], y.lanes[i], lane) ? -1 : 0));
    return vectorValue(mask, std::move(lanes));
}

}  // namespace

Value vectorBinary(IrBinaryOp op, const Value& left, const Value& right) {
    const ValueVector& a = expectVector(left);
    const ValueVector& b = expectVector(right);
    Lane lane = laneOf(a.type);
    if (op == IrBinaryOp::EQ || op == IrBinaryOp::NEQ) {
        bool equal = true;
        for (size_t i = 0; i < a.lanes.size() && equal; i++) equal = laneEqual(a.lanes[i], b.lanes[i], lane);
        return boolValue(op == IrBinaryOp::EQ ? equal : !equal);
    }
    std::vector<Value> lanes;
    lanes.reserve(a.lanes.size());
    for (size_t i = 0; i < a.lanes.size(); i++) lanes.push_back(laneBinary(op, a.lanes[i], b.lanes[i], lane));
    return vectorValue(a.type, std::move(lanes));
}

Value vectorUnary(IrUnaryOp op, const Value& operand) {
    Lane lane = laneOf(expectVector(operand).type);
    return mapLanes(operand, [&](const Value& x) {
        switch (lane.kind) {
            case Lane::Float: return floatValue(-x.asFloat());
            case Lane::Double: return doubleValue(-x.asDouble());
            default:
                if (op == IrUnaryOp::BIT_NOT) return longValue(wrapInteger(lane.type, ~x.asLong()));
                return longValue(wrapInteger(lane.type, (int64_t)(0 - (uint64_t)x.asLong())));
        }
    });
}

Value vectorCast(const Value& value, const IrType& to) {
    const ValueVector& v = expectVector(value);
    Lane from = laneOf(v.type);
    Lane into = laneOf(to);
    std::vector<Value> lanes;
    lanes.reserve(v.lanes.size());
    for (const Value& lane : v.lanes) lanes.push_back(convertLane(lane, from, into));
    return vectorValue(to, std::move(lanes));
}

namespace {

/** Bytes a value of the scalar [type] takes: an integer's width, 4 for a Float, 8 for a Double. */
size_t scalarBytes(const IrType& type) {
    if (const IrTypeInteger* integer = irAs<IrTypeInteger>(type)) return (size_t)integer->bits / 8;
    return irIs<IrTypeDouble>(type) ? 8 : 4;
}

/** Appends the [count] low bytes of [bits], least significant first, as the targets lay them out. */
void putBytes(std::vector<uint8_t>& out, uint64_t bits, size_t count) {
    for (size_t i = 0; i < count; ++i) out.push_back((uint8_t)(bits >> (8 * i)));
}

/** Appends [count] bytes of the scalar [value]: a real number's IEEE bits, an integer's low bytes. */
void putScalar(std::vector<uint8_t>& out, const Value& value, size_t count) {
    switch (value.kind()) {
        case ValueKind::Float: return putBytes(out, std::bit_cast<uint32_t>(value.asFloat()), count);
        case ValueKind::Double: return putBytes(out, std::bit_cast<uint64_t>(value.asDouble()), count);
        case ValueKind::Char: return putBytes(out, (uint32_t)value.asChar(), count);
        default: return putBytes(out, (uint64_t)expectLong(value), count);
    }
}

/** The scalar of [type] the bytes from [at] hold. */
Value scalarAt(const std::vector<uint8_t>& bytes, size_t at, const IrType& type) {
    uint64_t bits = 0;
    size_t count = scalarBytes(type);
    for (size_t i = 0; i < count; ++i) bits |= (uint64_t)bytes[at + i] << (8 * i);
    if (irIs<IrTypeFloat>(type)) return floatValue(std::bit_cast<float>((uint32_t)bits));
    if (irIs<IrTypeDouble>(type)) return doubleValue(std::bit_cast<double>(bits));
    if (irIs<IrTypeChar>(type)) return charValue((int32_t)(uint32_t)bits);
    return longValue(wrapInteger(type, (int64_t)bits));
}

}  // namespace

Value reinterpretBits(const Value& value, const IrType& to) {
    const IrTypeVector* vector = irAs<IrTypeVector>(to);
    size_t size = vector ? (size_t)vector->lanes * (size_t)IrTypes::laneBytes(to) : scalarBytes(to);
    std::vector<uint8_t> bytes;
    bytes.reserve(size);
    if (value.kind() == ValueKind::Vector) {
        const ValueVector& v = value.asVector();
        for (const Value& lane : v.lanes) putScalar(bytes, lane, (size_t)IrTypes::laneBytes(v.type));
    } else {
        putScalar(bytes, value, size);
    }
    if (bytes.size() != size) raiseState("as* needs equal sizes, got " + str((long long)bytes.size()) + " bytes for " + toString(to));
    if (!vector) return scalarAt(bytes, 0, to);
    std::vector<Value> lanes;
    size_t step = (size_t)IrTypes::laneBytes(to);
    for (size_t at = 0; at < size; at += step) lanes.push_back(scalarAt(bytes, at, vector->element));
    return vectorValue(to, std::move(lanes));
}

Value vectorIntrinsic(const std::string& name, const std::vector<Value>& args, const IrType& type) {
    auto argument = [&](size_t i) -> const Value& {
        if (i >= args.size()) raiseState(name + " takes more arguments");
        return args[i];
    };
    if (name == Intrinsics::SIMD_SPLAT) {
        const IrTypeVector& shape = irCast<IrTypeVector>(type);
        return vectorValue(type, std::vector<Value>((size_t)shape.lanes, toLane(argument(0), laneOf(type))));
    }
    if (name == Intrinsics::SIMD_MAKE) {
        Lane lane = laneOf(type);
        std::vector<Value> lanes;
        for (const Value& x : args) lanes.push_back(toLane(x, lane));
        return vectorValue(type, std::move(lanes));
    }
    if (name == Intrinsics::SIMD_LOAD) {
        const IrTypeVector& shape = irCast<IrTypeVector>(type);
        const ValueList& values = *expectList(argument(0));
        int64_t at = expectLong(argument(1));
        checkSpan(at, (size_t)shape.lanes, values.items.size());
        Lane lane = laneOf(type);
        std::vector<Value> lanes;
        for (int32_t i = 0; i < shape.lanes; i++) lanes.push_back(toLane(values.items[(size_t)at + (size_t)i], lane));
        return vectorValue(type, std::move(lanes));
    }
    if (name == Intrinsics::SIMD_STORE) {
        const ValueVector& v = expectVector(argument(0));
        ValueList& values = *expectList(argument(1));
        int64_t at = expectLong(argument(2));
        checkSpan(at, v.lanes.size(), values.items.size());
        for (size_t i = 0; i < v.lanes.size(); i++) values.items[(size_t)at + i] = v.lanes[i];
        return unitValue();
    }
    if (name == Intrinsics::SIMD_LANE) {
        const ValueVector& v = expectVector(argument(0));
        return v.lanes[laneIndex(argument(1), v.lanes.size())];
    }
    if (name == Intrinsics::SIMD_WITH) {
        const ValueVector& v = expectVector(argument(0));
        size_t at = laneIndex(argument(1), v.lanes.size());
        std::vector<Value> lanes = v.lanes;
        lanes[at] = toLane(argument(2), laneOf(v.type));
        return vectorValue(v.type, std::move(lanes));
    }
    if (name == Intrinsics::SIMD_SUM) {
        // Halves first: the upper half added to the lower one, until one lane is left.
        const ValueVector& v = expectVector(argument(0));
        Lane lane = laneOf(v.type);
        std::vector<Value> lanes = v.lanes;
        for (size_t n = lanes.size(); n > 1; n /= 2) {
            for (size_t i = 0; i < n / 2; i++) lanes[i] = laneBinary(IrBinaryOp::ADD, lanes[i], lanes[i + n / 2], lane);
        }
        return lanes[0];
    }
    if (name == Intrinsics::SIMD_MIN || name == Intrinsics::SIMD_MAX) {
        // `self` unless `rhs` is smaller (larger): a NaN in either keeps `self`'s lane.
        const ValueVector& a = expectVector(argument(0));
        const ValueVector& b = expectVector(argument(1));
        Lane lane = laneOf(a.type);
        bool min = name == Intrinsics::SIMD_MIN;
        std::vector<Value> lanes;
        for (size_t i = 0; i < a.lanes.size(); i++) {
            bool other = min ? laneLess(b.lanes[i], a.lanes[i], lane) : laneLess(a.lanes[i], b.lanes[i], lane);
            lanes.push_back(other ? b.lanes[i] : a.lanes[i]);
        }
        return vectorValue(a.type, std::move(lanes));
    }
    if (name == Intrinsics::SIMD_ABS) {
        Lane lane = laneOf(expectVector(argument(0)).type);
        return mapLanes(argument(0), [&](const Value& x) {
            switch (lane.kind) {
                case Lane::Float: return floatValue(std::fabs(x.asFloat()));
                case Lane::Double: return doubleValue(std::fabs(x.asDouble()));
                case Lane::Unsigned: return x;
                case Lane::Signed: return x.asLong() < 0 ? longValue(wrapInteger(lane.type, (int64_t)(0 - (uint64_t)x.asLong()))) : x;
            }
            return x;
        });
    }
    if (name == Intrinsics::SIMD_SQRT || name == Intrinsics::SIMD_FLOOR || name == Intrinsics::SIMD_CEIL || name == Intrinsics::SIMD_TRUNC) {
        double (*round)(double) = name == Intrinsics::SIMD_SQRT    ? static_cast<double (*)(double)>(std::sqrt)
                                  : name == Intrinsics::SIMD_FLOOR ? static_cast<double (*)(double)>(std::floor)
                                  : name == Intrinsics::SIMD_CEIL  ? static_cast<double (*)(double)>(std::ceil)
                                                                   : static_cast<double (*)(double)>(std::trunc);
        float (*roundFloat)(float) = name == Intrinsics::SIMD_SQRT    ? static_cast<float (*)(float)>(std::sqrt)
                                     : name == Intrinsics::SIMD_FLOOR ? static_cast<float (*)(float)>(std::floor)
                                     : name == Intrinsics::SIMD_CEIL  ? static_cast<float (*)(float)>(std::ceil)
                                                                      : static_cast<float (*)(float)>(std::trunc);
        return mapLanes(argument(0), [&](const Value& x) {
            return x.kind() == ValueKind::Float ? floatValue(roundFloat(x.asFloat())) : doubleValue(round(x.asDouble()));
        });
    }
    if (name == Intrinsics::SIMD_EQ) {
        return compareLanes(argument(0), argument(1), type, [](const Value& a, const Value& b, const Lane& l) { return laneEqual(a, b, l); });
    }
    if (name == Intrinsics::SIMD_NE) {
        return compareLanes(argument(0), argument(1), type, [](const Value& a, const Value& b, const Lane& l) { return !laneEqual(a, b, l); });
    }
    if (name == Intrinsics::SIMD_LT) {
        return compareLanes(argument(0), argument(1), type, [](const Value& a, const Value& b, const Lane& l) { return laneLess(a, b, l); });
    }
    if (name == Intrinsics::SIMD_LE) {
        return compareLanes(argument(0), argument(1), type,
                            [](const Value& a, const Value& b, const Lane& l) { return laneLess(a, b, l) || laneEqual(a, b, l); });
    }
    if (name == Intrinsics::SIMD_GT) {
        return compareLanes(argument(0), argument(1), type, [](const Value& a, const Value& b, const Lane& l) { return laneLess(b, a, l); });
    }
    if (name == Intrinsics::SIMD_GE) {
        return compareLanes(argument(0), argument(1), type,
                            [](const Value& a, const Value& b, const Lane& l) { return laneLess(b, a, l) || laneEqual(a, b, l); });
    }
    if (name == Intrinsics::SIMD_SELECT) {
        const ValueVector& mask = expectVector(argument(0));
        const ValueVector& a = expectVector(argument(1));
        const ValueVector& b = expectVector(argument(2));
        std::vector<Value> lanes;
        for (size_t i = 0; i < a.lanes.size(); i++) lanes.push_back(isSet(mask.lanes[i]) ? a.lanes[i] : b.lanes[i]);
        return vectorValue(a.type, std::move(lanes));
    }
    if (name == Intrinsics::SIMD_ANY || name == Intrinsics::SIMD_ALL) {
        const ValueVector& mask = expectVector(argument(0));
        bool any = false;
        bool all = true;
        for (const Value& lane : mask.lanes) {
            any = any || isSet(lane);
            all = all && isSet(lane);
        }
        return boolValue(name == Intrinsics::SIMD_ANY ? any : all);
    }
    if (name == Intrinsics::SIMD_TEXT) return stringValue(valueText(argument(0)));
    raiseState("unknown vector operation " + name);
}

}  // namespace azora::interp
