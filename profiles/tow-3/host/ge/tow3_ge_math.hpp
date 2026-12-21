#pragma once

#include <bit>
#include <cstdint>

namespace tow3 {

// Decodes a 24-bit PSP GE fixed-point float (top 8 exponent bits implied by
// the GE register encoding) into the host float representation.
inline float decode_float24(std::uint32_t data) noexcept {
    return std::bit_cast<float>((data & 0x00FFFFFFu) << 8u);
}

} // namespace tow3
