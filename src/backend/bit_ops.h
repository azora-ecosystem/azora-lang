// The integer instructions a `bridge func` of `std.math` stands for: how many
// zeros end or begin a `Long`'s bits, and how many of them are set.
#pragma once

#include "base/text.h"
#include "ir/ir.h"
#include "ir/mangling.h"

#include <bit>
#include <optional>

namespace azora {

enum class BitOp : uint8_t { TrailingZeros, LeadingZeros, BitCount };

/** The instruction a bridge named and typed as one of `std.math`'s stands for, or none. */
inline std::optional<BitOp> bitOpOf(const IrTopLevelExtern& item) {
    if (item.foreign || item.params.size() != 1) return std::nullopt;
    const IrTypeInteger* taken = irAs<IrTypeInteger>(item.params[0].second);
    const IrTypeInteger* given = irAs<IrTypeInteger>(item.returnType);
    if (!taken || taken->bits != 64 || !given || given->bits != 32) return std::nullopt;
    std::string name = unscopedName(item.name);
    if (name == "trailingZeros") return BitOp::TrailingZeros;
    if (name == "leadingZeros") return BitOp::LeadingZeros;
    if (name == "bitCount") return BitOp::BitCount;
    return std::nullopt;
}

/** What [op] makes of [bits]: 64 zeros for zero, as every backend's instruction answers. */
inline int32_t evaluateBitOp(BitOp op, uint64_t bits) {
    switch (op) {
        case BitOp::TrailingZeros: return std::countr_zero(bits);
        case BitOp::LeadingZeros: return std::countl_zero(bits);
        case BitOp::BitCount: return std::popcount(bits);
    }
    return 0;
}

}  // namespace azora
