// An integer of a stated width, in two's complement, computed in software.
//
// The value is carried as 32-bit limbs, little-endian, and every operation
// wraps to [bits] exactly as the hardware types do at their own widths.
// [isSigned] is the type's, not the value's: it decides comparison, division,
// shifting right and how the value prints.
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace azora {

struct WideInt {
    int32_t bits = 1;
    bool isSigned = false;
    std::vector<int32_t> limbs;

    /** [value] at [bits] bits, sign-extended or truncated as needed. */
    static WideInt of(int64_t value, int32_t bits, bool isSigned);
    /** The decimal or based digits of [text] at [bits] bits (`-`, `0x`/`0b`/`0o` and `_` accepted). */
    static WideInt parse(const std::string& text, int32_t bits, bool isSigned);

    /** The same value read at [bits] bits, as [isSigned] says. */
    WideInt at(int32_t bits, bool isSigned) const;

    bool isNegative() const;
    bool isZero() const;
    /** The position of the highest set bit, counting from one, or 0 for zero. */
    int32_t bitLength() const;
    /** The low 64 bits, read as the type reads them. */
    int64_t toLong() const;
    /** The value in decimal. */
    std::string toString() const;
    /** True for the same width and the same limbs. */
    bool equals(const WideInt& other) const;

    WideInt plus(const WideInt& other) const;
    WideInt minus(const WideInt& other) const;
    WideInt negated() const;
    WideInt times(const WideInt& other) const;
    WideInt div(const WideInt& other) const;
    WideInt rem(const WideInt& other) const;
    /** The quotient and remainder, both truncated toward zero; IllegalState "division by zero". */
    std::pair<WideInt, WideInt> divideAndRemainder(const WideInt& other) const;

    WideInt andWith(const WideInt& other) const;
    WideInt orWith(const WideInt& other) const;
    WideInt xorWith(const WideInt& other) const;
    WideInt inv() const;
    WideInt shiftedLeft(int32_t count) const;
    WideInt shiftedRight(int32_t count) const;
    /** Shifted right with zeros coming in, whatever the sign. */
    WideInt shiftedRightUnsigned(int32_t count) const;

    /** -1, 0 or 1, signed or unsigned as the type reads the value. */
    int compareTo(const WideInt& other) const;

    // Internals.
    int unsignedCompare(const WideInt& other) const;
    int64_t word(int32_t index) const;
    bool bitAt(int32_t bit) const;
    bool topBit() const;
    WideInt& masked();
    std::string magnitudeDecimal() const;
};

}  // namespace azora
