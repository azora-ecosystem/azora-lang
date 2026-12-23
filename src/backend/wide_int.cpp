// Software integers of any width.
#include "backend/wide_int.h"

#include "base/chars.h"
#include "base/failure.h"
#include "base/text.h"

#include <bit>

namespace azora {

namespace {

constexpr int32_t LIMB = 32;

int32_t limbCount(int32_t bits) { return (bits + LIMB - 1) / LIMB; }

/** Builds a value; a width below one bit fails with IllegalArgument. */
WideInt makeWide(int32_t bits, bool isSigned, std::vector<int32_t> limbs) {
    if (bits <= 0) failArgument("a width is at least one bit");
    WideInt w;
    w.bits = bits;
    w.isSigned = isSigned;
    w.limbs = std::move(limbs);
    return w;
}

int64_t unsignedWord(int32_t limb) { return (int64_t)(uint32_t)limb; }

}  // namespace

WideInt WideInt::of(int64_t value, int32_t bits, bool isSigned) {
    std::vector<int32_t> limbs((size_t)limbCount(bits), 0);
    if (!limbs.empty()) limbs[0] = (int32_t)(uint32_t)(uint64_t)value;
    if (limbs.size() > 1) limbs[1] = (int32_t)(uint32_t)((uint64_t)value >> LIMB);
    // A negative `Long` is all ones above its 64 bits.
    if (value < 0) {
        for (size_t i = 2; i < limbs.size(); i++) limbs[i] = -1;
    }
    WideInt w = makeWide(bits, isSigned, std::move(limbs));
    w.masked();
    return w;
}

WideInt WideInt::parse(const std::string& text, int32_t bits, bool isSigned) {
    std::u16string body = decodeWtf8(replaceAll(trim(text), "_", ""));
    bool negative = !body.empty() && body[0] == u'-';
    if (negative || (!body.empty() && body[0] == u'+')) body = body.substr(1);
    auto starts = [&](const char16_t* prefix) { return body.rfind(prefix, 0) == 0; };
    int radix = 10;
    if (starts(u"0x") || starts(u"0X")) {
        radix = 16;
    } else if (starts(u"0b") || starts(u"0B")) {
        radix = 2;
    } else if (starts(u"0o") || starts(u"0O")) {
        radix = 8;
    }
    if (radix != 10) body = body.substr(2);
    WideInt result = of(0, bits, isSigned);
    WideInt base = of(radix, bits, isSigned);
    for (char16_t c : body) {
        int digit = digitValue(c, radix);
        if (digit < 0) {
            fail("'" + encodeUtf8(std::u16string(1, c)) + "' is not a digit of base " + str(radix) + " in '" + text + "'");
        }
        result = result.times(base).plus(of(digit, bits, isSigned));
    }
    return negative ? result.negated() : result;
}

WideInt WideInt::at(int32_t newBits, bool newSigned) const {
    std::vector<int32_t> out((size_t)limbCount(newBits), 0);
    bool negative = isSigned && isNegative();
    int32_t fill = negative ? -1 : 0;
    for (size_t i = 0; i < out.size(); i++) out[i] = i < limbs.size() ? limbs[i] : fill;
    if (negative) {
        int32_t spare = (int32_t)limbs.size() * LIMB - bits;
        if (spare > 0 && !limbs.empty() && limbs.size() - 1 < out.size()) {
            size_t last = limbs.size() - 1;
            out[last] = out[last] | (int32_t)(0xFFFFFFFFu << (LIMB - spare));
        }
    }
    WideInt w = makeWide(newBits, newSigned, std::move(out));
    w.masked();
    return w;
}

bool WideInt::isNegative() const { return isSigned && topBit(); }

bool WideInt::isZero() const {
    for (int32_t limb : limbs) {
        if (limb != 0) return false;
    }
    return true;
}

int32_t WideInt::bitLength() const {
    for (size_t i = limbs.size(); i-- > 0;) {
        if (limbs[i] != 0) return (int32_t)i * LIMB + (LIMB - std::countl_zero((uint32_t)limbs[i]));
    }
    return 0;
}

int64_t WideInt::toLong() const {
    uint64_t low = limbs.size() > 0 ? (uint32_t)limbs[0] : 0;
    uint64_t high = limbs.size() > 1 ? (uint32_t)limbs[1] : 0;
    int64_t raw = (int64_t)((high << LIMB) | low);
    if (!isNegative() || bits >= 64) return raw;
    // Sign-extend from the width: the bits above it are the sign.
    return raw | (int64_t)(~0ULL << bits);
}

std::string WideInt::toString() const {
    if (isZero()) return "0";
    if (isNegative()) return "-" + negated().magnitudeDecimal();
    return magnitudeDecimal();
}

bool WideInt::equals(const WideInt& other) const { return bits == other.bits && limbs == other.limbs; }

WideInt WideInt::plus(const WideInt& other) const {
    std::vector<int32_t> out(limbs.size(), 0);
    uint64_t carry = 0;
    for (size_t i = 0; i < out.size(); i++) {
        uint64_t sum = (uint64_t)word((int32_t)i) + (uint64_t)other.word((int32_t)i) + carry;
        out[i] = (int32_t)(uint32_t)sum;
        carry = sum >> LIMB;
    }
    WideInt w = makeWide(bits, isSigned, std::move(out));
    w.masked();
    return w;
}

WideInt WideInt::minus(const WideInt& other) const { return plus(other.negated()); }

WideInt WideInt::negated() const {
    std::vector<int32_t> out(limbs.size(), 0);
    for (size_t i = 0; i < out.size(); i++) out[i] = ~limbs[i];
    WideInt w = makeWide(bits, isSigned, std::move(out));
    w.masked();
    return w.plus(of(1, bits, isSigned));
}

WideInt WideInt::times(const WideInt& other) const {
    std::vector<int32_t> out(limbs.size(), 0);
    for (size_t i = 0; i < limbs.size(); i++) {
        uint64_t carry = 0;
        for (size_t j = 0; j < limbs.size() - i; j++) {
            size_t at = i + j;
            uint64_t product = (uint64_t)word((int32_t)i) * (uint64_t)other.word((int32_t)j) + (uint64_t)(uint32_t)out[at] + carry;
            out[at] = (int32_t)(uint32_t)product;
            carry = product >> LIMB;
        }
    }
    WideInt w = makeWide(bits, isSigned, std::move(out));
    w.masked();
    return w;
}

WideInt WideInt::div(const WideInt& other) const { return divideAndRemainder(other).first; }

WideInt WideInt::rem(const WideInt& other) const { return divideAndRemainder(other).second; }

std::pair<WideInt, WideInt> WideInt::divideAndRemainder(const WideInt& other) const {
    if (other.isZero()) fail("division by zero");
    bool negativeQuotient = isNegative() != other.isNegative();
    WideInt left = isNegative() ? negated() : *this;
    WideInt right = other.isNegative() ? other.negated() : other;

    WideInt remainder = of(0, bits, isSigned);
    std::vector<int32_t> quotient(limbs.size(), 0);
    WideInt one = of(1, bits, isSigned);
    for (int32_t bit = bits - 1; bit >= 0; bit--) {
        remainder = remainder.shiftedLeft(1);
        if (left.bitAt(bit)) remainder = remainder.plus(one);
        if (remainder.unsignedCompare(right) >= 0) {
            remainder = remainder.minus(right);
            quotient[(size_t)(bit / LIMB)] = quotient[(size_t)(bit / LIMB)] | (int32_t)(1u << (bit % LIMB));
        }
    }
    WideInt q = makeWide(bits, isSigned, std::move(quotient));
    q.masked();
    WideInt r = remainder;
    return {negativeQuotient ? q.negated() : q, isNegative() ? r.negated() : r};
}

WideInt WideInt::andWith(const WideInt& other) const {
    std::vector<int32_t> out(limbs.size(), 0);
    for (size_t i = 0; i < out.size(); i++) out[i] = limbs[i] & other.limbs.at(i);
    WideInt w = makeWide(bits, isSigned, std::move(out));
    w.masked();
    return w;
}

WideInt WideInt::orWith(const WideInt& other) const {
    std::vector<int32_t> out(limbs.size(), 0);
    for (size_t i = 0; i < out.size(); i++) out[i] = limbs[i] | other.limbs.at(i);
    WideInt w = makeWide(bits, isSigned, std::move(out));
    w.masked();
    return w;
}

WideInt WideInt::xorWith(const WideInt& other) const {
    std::vector<int32_t> out(limbs.size(), 0);
    for (size_t i = 0; i < out.size(); i++) out[i] = limbs[i] ^ other.limbs.at(i);
    WideInt w = makeWide(bits, isSigned, std::move(out));
    w.masked();
    return w;
}

WideInt WideInt::inv() const {
    std::vector<int32_t> out(limbs.size(), 0);
    for (size_t i = 0; i < out.size(); i++) out[i] = ~limbs[i];
    WideInt w = makeWide(bits, isSigned, std::move(out));
    w.masked();
    return w;
}

WideInt WideInt::shiftedLeft(int32_t count) const {
    if (count <= 0) return *this;
    if (count >= bits) return of(0, bits, isSigned);
    std::vector<int32_t> out(limbs.size(), 0);
    int32_t whole = count / LIMB;
    int32_t part = count % LIMB;
    for (int32_t i = (int32_t)limbs.size() - 1; i >= 0; i--) {
        int32_t from = i - whole;
        if (from < 0) continue;
        uint64_t value = (uint32_t)limbs[(size_t)from];
        value = value << part;
        if (part > 0 && from > 0) value = value | ((uint64_t)(uint32_t)limbs[(size_t)(from - 1)] >> (LIMB - part));
        out[(size_t)i] = (int32_t)(uint32_t)value;
    }
    WideInt w = makeWide(bits, isSigned, std::move(out));
    w.masked();
    return w;
}

WideInt WideInt::shiftedRight(int32_t count) const {
    if (count <= 0) return *this;
    int32_t fill = isNegative() ? -1 : 0;
    if (count >= bits) {
        WideInt w = makeWide(bits, isSigned, std::vector<int32_t>(limbs.size(), fill));
        w.masked();
        return w;
    }
    std::vector<int32_t> out(limbs.size(), fill);
    int32_t whole = count / LIMB;
    int32_t part = count % LIMB;
    for (size_t i = 0; i < limbs.size(); i++) {
        size_t from = i + (size_t)whole;
        if (from >= limbs.size()) continue;
        uint64_t value = (uint64_t)(uint32_t)limbs[from] >> part;
        if (part > 0) {
            uint64_t above = from + 1 < limbs.size() ? (uint32_t)limbs[from + 1] : (uint32_t)fill;
            value = value | (above << (LIMB - part));
        }
        out[i] = (int32_t)(uint32_t)value;
    }
    WideInt w = makeWide(bits, isSigned, std::move(out));
    w.masked();
    return w;
}

WideInt WideInt::shiftedRightUnsigned(int32_t count) const { return at(bits, false).shiftedRight(count).at(bits, isSigned); }

int WideInt::compareTo(const WideInt& other) const {
    if (isSigned) {
        bool leftNegative = isNegative();
        bool rightNegative = other.isNegative();
        if (leftNegative != rightNegative) return leftNegative ? -1 : 1;
    }
    return unsignedCompare(other);
}

int WideInt::unsignedCompare(const WideInt& other) const {
    for (size_t i = limbs.size(); i-- > 0;) {
        int64_t left = word((int32_t)i);
        int64_t right = other.word((int32_t)i);
        if (left != right) return left < right ? -1 : 1;
    }
    return 0;
}

int64_t WideInt::word(int32_t index) const { return index < (int32_t)limbs.size() ? unsignedWord(limbs[(size_t)index]) : 0; }

bool WideInt::bitAt(int32_t bit) const {
    return bit < bits && (((uint32_t)limbs[(size_t)(bit / LIMB)] >> (bit % LIMB)) & 1u) == 1u;
}

bool WideInt::topBit() const { return bitAt(bits - 1); }

WideInt& WideInt::masked() {
    int32_t spare = (int32_t)limbs.size() * LIMB - bits;
    if (spare > 0 && !limbs.empty()) limbs.back() = limbs.back() & (int32_t)(0xFFFFFFFFu >> spare);
    return *this;
}

std::string WideInt::magnitudeDecimal() const {
    int32_t room = bits >= 64 ? bits : 64;
    WideInt value = makeWide(bits, false, limbs).at(room, false);
    WideInt billion = of(1000000000LL, room, false);
    std::vector<std::string> chunks;
    while (!value.isZero()) {
        auto [quotient, remainder] = value.divideAndRemainder(billion);
        chunks.push_back(str((long long)remainder.toLong()));
        value = quotient;
    }
    if (chunks.empty()) return "0";
    std::string out = chunks.back();
    for (int32_t i = (int32_t)chunks.size() - 2; i >= 0; i--) {
        const std::string& chunk = chunks[(size_t)i];
        out += std::string(chunk.size() < 9 ? 9 - chunk.size() : 0, '0') + chunk;
    }
    return out;
}

}  // namespace azora
